# event-ring-v2: first-principles per-process CapSpace, decoupled Endpoint/EventRing, reserved-credit backpressure, and unified EventSources

**Date**: 2026-12-20
**Status**: Accepted

## Problem

The Phase 1/2 `EventRing` prototype (`cafcd1752`) demonstrated `1.55x` to `3.65x` single-core instruction speedups over `ChannelDispatcher` + `PortDispatcher` + `VirtualInterruptDispatcher`, but retained five prototype compromises that prevent it from replacing mature microkernel IPC and event primitives across all real-world workloads:

1. **Global `KernelRingEngine::m_lock` and hardcoded `32`-entity ceilings**: capability resolution and SQ routing serialized behind one global `sync::Mutex` across all processes, with fixed `MAX_DOMAINS = 32` and `MAX_RINGS = 32` tables side-bolted onto `ProcessDispatcher` via `KoId` and `m_sandbox_token`.
2. **Conflation of logical service capability (`Endpoint`) and per-thread execution queue (`EventRing`)**: client `Send` capabilities pointed directly at one SPSC `EventRing`, precluding multi-threaded server worker pools (MPMC) and requiring a `RingMeta::receiver` workaround for crash hot-respawn.
3. **Pop-before-route SQ draining and unreserved CQ capacity**: `enter_ring` advanced `sq_ctrl.head` before routing, silently dropping submissions when a fixed 16-entry destination CQ filled, and allowed bursty RPC traffic to exhaust CQ slots needed by hardware interrupts.
4. **No wait deadlines, kernel timer completions, or generic object lifecycle observation**: `ring_enter` lacked a timeout `deadline`, and supervisors still depended on `PortDispatcher` / `object_wait_async` for timers and child-process termination (`Signals::Terminated`).
5. **Single-capability transaction limit and verbose synchronous client boilerplate**: a single 64-byte SQE carried at most one `CapTransferDesc` (unlike multi-handle startup messages), and userspace lacked a concise typed synchronous client wrapper comparable to `rpc::Channel`.

## Goals and non-goals

- **Goals**:
  - Embed per-process `DomainCapSpace` directly in `ProcessDispatcher` with torn-read-free lockless generational `CapTable::resolve` (`4 x std::atomic<u64>` word snapshot + generation double-check), removing the global `Mutex` from the `enter_ring` hot path and coalescing per-destination `RingRuntime::cq_lock` acquisitions and local `ReplySlot` allocations.
  - Decouple `PrimitiveKind::Endpoint` (logical badged capability target supporting `1..K` attached worker `EventRing`s for lock-free per-worker SPSC + multi-core MPMC distribution and crash hot-rebind) from `PrimitiveKind::EventRing` (configurable `16..256`-entry contiguous shared VMO per execution thread).
  - Guarantee mathematical zero silent packet loss and zero dropped hardware/system events via **in-place SQ cursor commit** (`sq_ctrl.head` advances only across accepted SQEs, returning `Status::ShouldWait` or parking under `RingEnterOptions::WaitSend`) and **static Oneshot CQ slot reservation** (`free_slots > reserved_bound - in_flight_bound`).
  - Unify deadlines, `PrimitiveKind::TimerToken` (`ours::time::Timer`), and `PrimitiveKind::SignalToken` (`object::SignalObserver` on `ProcessDispatcher` and other `Dispatcher`s) onto `EventRing`, add `SQE_FLAG_CHAIN` all-or-nothing multi-capability transactions, and provide a two-line typed `event_ring::RingClient`.
  - Verify on the exact same 6 benchmark scenarios (`Stage 3` vs `Stage 2` vs traditional baseline + 1-syscall `channel_call` fast path + SMP multi-worker contention) whether this full generality incurs any performance regression.
- **Non-goals**:
  - Deleting legacy `ChannelDispatcher`, `PortDispatcher`, or `InterruptDispatcher` in this branch before all production drivers and services migrate.
  - Modifying the scheduler's Fair/EEVDF discipline (`kernel/kernel/task/fair.cpp`).

## Design

Four orthogonal primitives replace the monolithic side-table design:

1. **Per-Process `DomainCapSpace` & Torn-Read-Free Lockless `CapTable`**:
   - `ProcessDispatcher` holds an `ustl::Arc<event_ring_k::DomainCapSpace>` directly (`m_cap_space`), reclaimed deterministically in `finish_dead_transition()`.
   - `ecs_cap::CapTable` stores each 32-byte `Capability` as four `std::atomic<u64>` words. Writers serialize under `DomainCapSpace::write_lock` (`SpinLock`), writing all four words while `m_generations[i]` is even before publishing odd `gen + 1` (`release`), and transitioning `m_generations[i]` to even `gen + 1` (`release`) on removal without zeroing the words until reuse. Lockless readers load `g1` (`acquire`), load the four `u64` words (`relaxed`), execute `atomic_thread_fence(acquire)`, and verify `g2 == g1 == slot.generation`, guaranteeing torn-read freedom in five `mov` instructions on x86-64 with zero reader locks.
2. **Decoupled `Endpoint` and Multi-Page `EventRing`**:
   - `ring_create` accepts `RingCreateOptions::Cap32` through `Cap256` (default `16`), allocating physically contiguous pinned pages via `VmoDispatcher::create_contiguous` mapped through `DynamicRingView`.
   - `endpoint_create` allocates an `Endpoint` entity (`PrimitiveKind::Endpoint`) holding up to `MAX_ENDPOINT_WORKERS` (`8`) attached worker `RingId`s (`EndpointOp::AttachRing` / `DetachRing` via SQEs). Routing reads the active worker table atomically: direct to `workers[0]` when `worker_count == 1`, or badge-hashed (`badge % worker_count`, round-robin when `badge == 0`) across `K` worker rings for MPMC scaling while keeping every worker ring lock-free SPSC in Ring 3. Direct `Send` to an `EventRing` capability remains valid as the degenerate 1-worker case.
3. **Reserved-Credit Flow Control, Local `ReplySlot`s, and Coalesced Batch Locking**:
   - Each `RingRuntime` owns its leaf `cq_lock` (`SpinLock`, `IrqSaveAndPreemptDisable`), its `ReplySlot` bitmask/routes (eliminating global `SoaObjectPool` CAS loops on two-way RPCs), `reserved_bound` and `in_flight_bound` counters, `wake_event`, and `space_wake_event`.
   - Bound Oneshot `EventSource`s (`HwToken`, `TimerToken`, `SignalToken`) increment `reserved_bound` at `Bind`. Regular RPCs require `free_cq_slots > (reserved_bound - in_flight_bound)` and per-session `QuotaLedger` credit, mathematically guaranteeing that Oneshot IRQs, timers, and lifecycle signals always find a free CQ slot even when RPCs saturate the ring.
   - `enter_ring` peeks SQEs in place, groups consecutive inline SQEs targeting the same `RingRuntime` under a single `cq_lock` acquisition and single `wake_event.signal()`, and commits `sq_ctrl.head` only for accepted SQEs. On `ShouldWait`, uncommitted SQEs remain intact at `sq_ctrl.head` (sleeping on `space_wake_event` up to `deadline` when `RingEnterOptions::WaitSend` is set).
4. **Unified `EventSource` (`HwToken`, `TimerToken`, `SignalToken`) and `SQE_FLAG_CHAIN`**:
   - `ring_enter` takes `Instant deadline` (with a 5-argument inline C++ overload defaulting to `INSTANT_INFINITE`), passing `time::Deadline::at(TimePoint<>(deadline))` to `sync::Event::wait`.
   - `TimerToken` embeds `ours::time::Timer`, accepting `TimerOp::{Bind, Arm, Cancel, Unbind}` SQEs and posting `CompletionKind::TimerExpired` from timer interrupt context into its reserved CQ slot.
   - `SignalToken` embeds an `object::SignalObserver` attached to an imported `object::Dispatcher` (such as a child `ProcessDispatcher`), posting `CompletionKind::SignalObserved` with the observed `Signals` mask into its reserved CQ slot on match.
   - `SQE_FLAG_CHAIN` links contiguous SQEs into an atomic transaction validated and committed under one `cq_lock` hold (all-or-nothing if destination free slots `< chain_len`).

Lock hierarchy (`lockdep`-enforced DAG):
`control_lock` (`Mutex`, cold creation/teardown/global sweep only) -> `DomainCapSpace::write_lock` (`SpinLock`, cold capability installation/removal) -> `Actor::lock` (`Endpoint` / `HwToken` / `Timer` / `Signal` `SpinLock`) -> `RingRuntime::cq_lock` (leaf IRQ-safe `SpinLock`). Hot-path `enter_ring` inline RPCs take **only** leaf `RingRuntime::cq_lock`.

## Alternatives considered

- **Writing synthetic `ShouldWait` error CQEs back into the sender's CQ when the destination CQ is full**: Rejected as an ad-hoc patch because the sender's own CQ can simultaneously be full (causing cascading drops) and it destroys SQ ordering; keeping rejected SQEs in place at `sq_ctrl.head` with `WaitSend` credit wakeup is exact and lossless.
- **Making `SharedRingPage` an MPMC ring with user-space CAS loops**: Rejected because user-space MPMC CAS penalizes every single-threaded SPSC operation and exposes shared indices to cross-thread contention; attaching `1..K` SPSC worker `EventRing`s to a logical `Endpoint` preserves 0-CAS SPSC rings per thread while scaling across `K` cores.
- **Dedicated syscalls for timers, endpoint binding, and multi-handle writes**: Rejected because SQE dispatch on `PrimitiveKind::{Endpoint, HwToken, TimerToken, SignalToken}` plus `SQE_FLAG_CHAIN` batches all control and I/O operations into `ring_enter`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| First-principles V2 unification (`CapSpace` in `ProcessDispatcher`, `Endpoint`/`EventRing` split, reserved-slot in-place backpressure, `EventSource` + `SQE_FLAG_CHAIN`) | 1. Patch locks and bounce-back error CQEs on V1 `KernelRingEngine`; 2. Rebuild cleanly around the 4 orthogonal first-principles primitives and benchmark V2 vs V1 on all 6 scenarios | Option 2 | Comprehensive V2 design covering all traditional communication cases will likely pay a performance trade-off/loss on the original 6 benchmark scenarios compared to V1 (`Stage 2`) | Option 2 (2026-12-20) |

## Testing and verification

- Host unit tests (`ecs_cap`, `event_ring`, `svc_coro`): torn-read-free `CapTable`, `DynamicRingView` (`16..256`), `SQE_FLAG_CHAIN`, `TimerExpired` / `SignalObserved` coroutine awaiters, and `RingClient`.
- In-kernel `ktest` (`kernel/tests/event_ring_test.cpp`): all existing suites plus multi-page `Cap64` rings, `Endpoint` multi-worker MPMC distribution and crash rebind, full-CQ RPC backpressure (`WaitSend`) with concurrent zero-drop physical/virtual IRQ + `TimerToken` delivery into reserved slots, `ring_enter` `deadline` `Status::TimeOut`, `SignalToken` on `Dispatcher` signals, and `SQE_FLAG_CHAIN` atomic multi-capability transactions.
- Ring-3 `shell_tests.cpp` (`dbg` and `rel` QEMU boots): end-to-end `RingClient`, child-process `ProcessDispatcher` `Signals::Terminated` via `SignalToken`, `TimerToken` wakeup, and `kv_vault` crash hot-respawn.
- Quantitative benchmarks (`docs/perf/261220/event-ring-ipc.md`): re-run the exact 6 scenarios (`Stage 3` V2 vs `Stage 2` V1 vs traditional baseline), plus a Zircon-style 1-syscall `channel_call` kernel baseline and 2-CPU SMP concurrent worker stress benchmark, via `scripts/perf_stats.py`.

## Open questions

None
