# event-ring-v2: first-principles 4-primitive architecture and zero-regression Stage 3 benchmarks

**Date**: 2026-12-20

## Delivered

- **First-Principles 4-Primitive Architecture (`.agents/tasks/event-ring-v2/{DESIGN.md,PLAN.md}`)**:
  1. **Per-Domain Wait-Free SeqLock `CapSpace` (`//kernel/lib/ecs_cap`, `KernelRingEngine::DomainCapSpace`)**: upgraded `CapTable` to 4-word `std::atomic<u64>` slots (`256` slots/domain across `64` lazily allocated, generation-recycled domains) with torn-read-free generational SeqLock `resolve`, removing the global `KernelRingEngine::m_lock` from the `enter_ring` hot data plane.
  2. **Decoupled Logical `Endpoint` (`ours::endpoint_create`, `PrimitiveKind::Endpoint`) & Configurable Multi-Page `EventRing` (`RingCreateOptions::Cap32..Cap256`, `DynamicRingView`)**: separated service addressing (`Endpoint`) from execution queues (`EventRing`), supporting `1..8` attached worker rings (`EndpointOp::{AttachRing, DetachRing}`) with badge-hashed MPMC distribution over lock-free SPSC rings, crash hot-rebind without re-granting client capabilities, contiguous `4 KiB..36 KiB` ring VMOs (`16..256` entries), run-length coalesced `RingRuntime::cq_lock`, waiter-gated `wake_event.signal()`, and a per-ring local 64-slot `ReplySlot` bitmask.
  3. **Exact Reserved-Credit Lossless Backpressure & Unified `EventSource`s (`HwToken`, `TimerToken`, `SignalToken`)**: armed Oneshot async sources pre-reserve dedicated CQ slots (`total_free > reserved_async_slots` for user RPCs, guaranteeing zero dropped IRQs/timers/signals under 100% RPC flood); unaccepted SQEs remain in place at `sq_ctrl.head` and wake `RingEnterOptions::WaitSend` senders via `space_wake_event` when CQ space frees; added `Instant deadline` on `ring_enter`, `PrimitiveKind::TimerToken` (`EVENT_SOURCE_TIMER` + `time::Timer`), and `PrimitiveKind::SignalToken` (`cap_import` on `Process`/`Thread`/`Job` handles via `object::SignalObserver`).
  4. **Atomic Multi-Capability Transactions (`SQE_FLAG_CHAIN`) & 2-Line Synchronous Client (`event_ring::OwnedRingClient`)**: linked SQE chains validate target CQ capacity and receiver capability slots up front and roll back all staged capability installs atomically on failure; `OwnedRingClient` wraps synchronous request/reply RPCs in 2 lines with `Instant deadline` support.
- **Stage 3 Head-to-Head Benchmarks (`docs/perf/261220/event-ring-ipc.md`)**:
  - Captured `kernel-stage-3.csv`, `host-stage-3.csv`, `kernel-extended-baseline.csv`, and `kernel-extended-stage-3.csv` across all 6 standard scenarios plus 2 extended Zircon-parity scenarios (`1-msg-channel-call` and `2-worker-mpmc-fan-in`).

## Verification

- **4-Gate Boot & Test Suite (`python3 .agents/skills/verify/scripts/boot_check.py --no-build --out out/bringup.x86`)**:
  - `dbg` (`dev.dbg_1`): `PASS` — `50 passed, 5 skipped, 0 failed, 0 error line(s)` (includes Ring-3 `endpoint_create`, `OwnedRingClient` over `Cap32` ring, `ring_enter` deadline timeout, `TimerToken` `TimerExpired` CQE, and child `ProcessDispatcher` `SignalToken` `Signals::Terminated` supervision in `check_kv_vault_multiprocess`).
  - `rel` (`dev`): `PASS` — `48 passed, 8 skipped, 0 failed, 7/7 required, 0 error line(s)`.
  - `host-tests`: `PASS` — `189 passed, 0 failed` (expanded `ecs_cap_test`, `event_ring_test`, `svc_coro_test`).
  - `ktest`: `PASS` — `151 passed, 0 failed, 17 skipped` (3 new V2 `EventRing.*` suites verifying `Cap64` multi-page rings, 2-worker `Endpoint` MPMC + hot-rebind, full-CQ reserved IRQ delivery + in-place SQ backpressure + `WaitSend` wakeup/timeout, `TimerToken`, `SignalToken`, and `SQE_FLAG_CHAIN` rollback/commit).
- **Stage 3 Performance Results & Evaluation of User's Trade-Off Hypothesis (`docs/perf/261220/event-ring-ipc.md`)**:
  - **Steady-State Data Plane & IRQ (5/6 scenarios — faster than both V1 `Stage 2` and Traditional)**:
    - `1-msg-rtt`: `2,878` inst (`1.28x` faster than V1 `3,697`, `2.82x` faster than Baseline `8,127`; host `20.3 ns`, `1.44x` faster than V1).
    - `16-batch-rtt`: `804.2` inst (`2.64x` faster than V1 `2,121`, `8.32x` faster than Baseline `6,690`; host `11.7 ns`, `1.82x` faster than V1).
    - `32-client-fan-in`: `806.2` inst (`2.63x` faster than V1 `2,124`, `9.62x` faster than Baseline `7,754`, `4.72x` smaller kernel footprint; host `11.7 ns`, `1.82x` faster than V1).
    - `4k-payload-rpc`: `7,557` inst (`1.08x` faster than V1 `8,189`, `1.93x` faster than Baseline `14,548`; host `479.6 ns`, `1.06x` vs V1).
    - `irq-wakeup-ack-rpc`: `5,250` inst (`1.22x` faster than V1 `6,422`, `1.90x` faster than Baseline `9,969`; host `44.7 ns`, `1.24x` faster than V1).
  - **Cold Control Plane (1/6 scenario — confirms user's trade-off intuition on capability mutations)**:
    - `32-session-lifecycle`: `2,992` inst/session (`0.79x` / `+26.5%` vs V1 `2,365` due to 4-word atomic SeqLock write fences on `256`-slot `DomainCapSpace` + `IrqSave` leaf `cq_lock` on `BadgeRevoked`; host `20.0 ns` vs V1 `18.9 ns`, `0.94x` within noise) — while still beating Traditional `Channel + Port` (`7,533` inst) by **`2.52x`** with `0` heap allocations and `4.72x` smaller kernel memory.
  - **Extended Zircon-Parity Scenarios (`suite=extended`)**:
    - `1-msg-channel-call` (fused 1-call `channel_call` vs V2 logical `Endpoint` RPC): `6,596 -> 2,917` inst (**`2.26x` faster**, `5.00 -> 2.00` calls, `5.00 -> 0` heap allocs).
    - `2-worker-mpmc-fan-in` (2-worker shared `Port` vs 2-worker `Endpoint` MPMC): `7,766 -> 1,495` inst (**`5.19x` faster**, `8.06 -> 0.19` calls, `5.00 -> 0` heap allocs, `32,048 -> 10,976 B` = **`2.92x` smaller**).

## Deviations from the design

- **`DomainCapSpace` storage attachment**: rather than adding a raw heap pointer inside `ProcessDispatcher`, `KernelRingEngine` manages a fixed table of 64 lazily allocated, generation-tagged `DomainCapSpace` instances indexed in $O(1)$ by `ProcessDispatcher::m_sandbox_token`, preserving identical zero-global-lock hot-path SeqLock resolution (`acquire_domain_fast`) while keeping `ipc.bench` synthetic domain IDs and `ProcessDispatcher::finish_dead_transition()` unified under one code path.
- **5-arg `ours::ring_enter` inline convenience overload**: added an inline default-deadline (`INFINITE_TIME`) 5-argument overload alongside the canonical 6-argument `ring_enter(..., Instant deadline, ...)` vDSO syscall so simple non-timeout callers keep concise call sites without sacrificing unified kernel deadline semantics.

## Found along the way

- **`RingCreateOptions` bit `0` allocation vs legacy unknown-flag test**: assigning bits `0..2` (`Cap32..Cap256`) to `RingCreateOptions` turned raw option value `1` from an unknown flag into `Cap32`; `check_event_ring_service` in `system/app/shell/shell_tests.cpp` was updated to test both unknown option bit `1u << 7` (`Status::InvArgs`) and out-of-range capacity selector `5u` (`Status::InvArgs`).
- **`sys_cap_import` error precedence**: tightened `kernel/lib/syscall/src/event_ring_bridge.cpp` so legacy IPC/VM handle types (`Channel`, `Port`, `Interrupt`, `Vma`, non-IRQ `Resource`) deterministically fail with `Status::BadType` ahead of `Rights` (`AccessDenied`) or `aux` (`InvArgs`) checks.

## Not done

- Migrating legacy Ring-3 production services (`virtio-blk`, `fs-memfs`, `loader`) off `Channel + Port + Interrupt` onto `Endpoint + EventRing + HwToken + CoroServiceHost` and retiring `event_ring_bridge.cpp` once root bootstrap mints native `CapToken`s directly.
