# event-ring-framework: unified capability-actor EventRing framework, multi-process service, and IPC benchmarks

**Date**: 2026-12-20
**Status**: Implemented

## Problem

Phase 1 established the ECS `CapTable`, shared-VMO `EventRing`, `StateVault`, and single-method `CoroServiceHost` foundation (`refactor-object-and-services`), but retained four MVP simplifications that would force ad-hoc patches if left unabstracted:

- **Special-cased descriptor routing and capability transfer**: `KernelRingEngine` only routed `SubmissionEntry` targets of `PrimitiveKind::EventRing` and hard-coded `PayloadMode::FrameSlice` for read-only `FrameObject` windows rather than supporting general capability delegation (`EventRing`, `FrameObject`, `HwToken`, badged session capabilities) or non-IPC kernel actors.
- **Global sleeping lock and linear domain scan**: `KernelRingEngine` scanned live domains linearly by `KoId`, held one sleeping `sync::Mutex` across completion pushes (preventing hard-IRQ `L1` delivery and multi-ring concurrency), and offered only non-blocking `ring_enter` polling without per-ring blocking sleep/wakeup.
- **Single-method / IRQ-only coroutine suspension**: `CoroServiceHost` dispatched a single `RpcMethod` per `pump` call and suspended coroutines exclusively on `u32 irq_vector`, preventing multi-method service protocols and nested coroutine sub-RPCs over the same `EventRing`.
- **Single-process demonstration and unquantified throughput**: Ring-3 verification ran inside `shell`'s address space without cross-process spawning/crash hot-respawn, direct `ours::irq` hardware/virtual interrupt binding, or quantitative microbenchmarks against legacy `Channel` + `Port` + `loop::Loop`.

## Goals and non-goals

- Generalize `KernelRingEngine` so every kernel primitive (`PrimitiveKind::EventRing`, `PrimitiveKind::HwToken`, and future primitives) acts as an addressable `SubmissionEntry` target (`Capability::kind` dispatch), driving `HwToken` (`Bind`, `Ack`, `Unbind`, `Trigger`) inside `ring_enter` batches with zero dedicated interrupt syscalls.
- Unify cross-domain capability delegation under `PayloadMode::CapTransfer` (`CapTransferDesc`), supporting attenuated and optionally badged transfer of any `Capability` carrying `CapRights::Grant` across `Send`, `OneWay`, and `Reply` descriptors, while isolating legacy handle coexistence into one removable bridge syscall (`cap_import`).
- Bind an $O(1)$ generational sandbox token directly on `ProcessDispatcher` with automatic root-quota revocation in `ProcessDispatcher::finish_dead_transition()`, and replace global CQ locking with per-ring leaf IRQ-safe `SpinLock`s, kernel-authoritative `kernel_cq_tail` shadow indices, and per-ring `sync::Event` blocking wakeup (`RingEnterOptions::Wait`).
- Upgrade `svc_coro` with `consteval` collision-checked `Protocol<Methods...>` variadic dispatch and unified `CompletionTicket { CompletionKind kind; u64 match_key; }` coroutine awaiters (`co_await ctx.wait_for_irq(...)`, `co_await ctx.wait_and_ack_irq(...)`, and `co_await ctx.call<Method>(...)`).
- Ship a standalone Ring-3 service executable (`//system/service/kv_vault`) verified across real child-process spawn, `ring_enter(Wait)` blocking wakeup, multi-method RPCs, in-band `CapTransfer`, `HwToken` IRQ `co_await`, `task_kill` teardown, and hot-respawn onto the surviving `EventRing` and `StateVault`, plus reproducible host and in-kernel benchmarks documented in `docs/perf/261220/event-ring-ipc.md`.
- Non-goal: deleting legacy `Channel`/`Port` callers across existing BootFS/VFS components on this branch before full ecosystem migration.

## Design

### Unified capability-actor dispatch and in-band `CapTransfer`

- **Primitive dispatch by `Capability::kind`**: `KernelRingEngine::route_one` resolves `sqe.target_slot` once and dispatches on `target_cap.kind`:
  - `PrimitiveKind::EventRing`: routes `RpcRequest` (`Send`, minting a quota-charged one-shot `ReplyToken`) or `OneWayMessage` (`OneWay`) into the target ring's CQ.
  - `PrimitiveKind::HwToken`: dispatches `HwTokenOp` (`Bind = 1`, `Ack = 2`, `Unbind = 3`, `Trigger = 4`) to the static `HwTokenRuntime` actor. When invoked with `SubmissionOp::Send`, posts an immediate `CompletionKind::RpcResponse` carrying the kernel `Status` onto `sqe.aux_slot`; when invoked with `SubmissionOp::OneWay` (such as batched `Ack` alongside `Reply`), executes fire-and-forget with zero extra syscalls.
- **Unified `PayloadMode::CapTransfer`**: `CapTransferDesc` (`32` bytes) encodes `{cap_slot, rights_mask, expected_kind, flags, badge_or_offset, aux_length}`. Across distinct domains, the engine requires `CapRights::Grant` on `cap_slot`, attenuates rights (deriving a dedicated child session quota node when stamping a non-zero badge, or validating `[offset, offset + length)` when `CAP_XFER_FRAME_SLICE` is set on a `FrameObject`), installs the derived capability into the receiver's `CapTable`, and rewrites `cap_slot` in the delivered CQE—rolling back atomically if CQ enqueue fails.
- **Isolated coexistence bridge (`cap_import`)**: A single removable bridge syscall (`cap_import(handle, aux, rights_mask, out_cap)` in `kernel/lib/syscall/src/event_ring_bridge.cpp`) imports a bootstrap `EventRing` VMO, a general `FrameObject` VMO, a physical IRQ line authorized by an `RsrcKind::Irq` `ResourceDispatcher`, or a virtual `HwToken` (`Uandle::Invalid`, `HW_TOKEN_VIRTUAL`) into the caller's `CapTable`. All subsequent cross-process capability delegation flows in-band via `PayloadMode::CapTransfer`.

### Lock hierarchy, $O(1)$ domain binding, and hard-IRQ CQ delivery

- **$O(1)$ `ProcessDispatcher` sandbox binding**: `ProcessDispatcher` stores an opaque `std::atomic<u64> m_sandbox_token{0}` and invokes a boot-registered teardown callback inside `finish_dead_transition()` (after `m_handle_table->clean()` and before raising `Signals::Terminated`), keeping `kernel/object` decoupled from `kernel/lib/event_ring_k` while guaranteeing $O(1)$ domain lookup and deterministic quota/IRQ cleanup on process death.
- **Strict 5-level cycle-free lock hierarchy**:
  1. `KernelRingEngine::m_lock` (`sync::Mutex`, thread-context capability/pool control plane; never acquired from interrupt callbacks).
  2. `irq::Line::m_lock` (`L1`, `SpinLock` with `IrqSaveAndPreemptDisable`).
  3. `HwTokenRuntime::lock` (`L2`, `SpinLock` with `IrqSaveAndPreemptDisable`).
  4. `RingRuntime::cq_lock` (`L3`, leaf `SpinLock` with `IrqSaveAndPreemptDisable`).
  5. `sync::Event` `WaitQueue` spinlock and scheduler run-queue locks.
- **Kernel-authoritative CQ producer & `RingEnterOptions::Wait`**: Each `RingRuntime` tracks `live_generation`, `SharedPage *page`, `u32 kernel_cq_tail`, and `sync::Event wake_event` under `L3`. Every CQE producer (IPC or `L1` hard-IRQ `on_hw_interrupt`) validates `kernel_cq_tail - user_head <= RING_CAPACITY` using `kernel_cq_tail` rather than untrusted user-writable `cq_ctrl.tail`, writes the CQE, publishes `cq_ctrl.tail` with release semantics, and signals `wake_event`. A `ring_enter(..., RingEnterOptions::Wait, ...)` caller drops `m_lock`, checks readiness and calls `wake_event.unsignal()` under `L3` when empty, then sleeps interruptibly in `wake_event.wait()` with zero engine locks held.

### Variadic `Protocol<Methods...>` and `CompletionTicket` coroutines

- **`Protocol<Methods...>`**: Compile-time `consteval` verification rejects duplicate 64-bit FNV-1a ordinals at build time and generates a zero-overhead fold dispatch over overloaded handler callables, storing per-slot type-erased reply finishers so coroutines with distinct `Response` types can suspend concurrently in one fixed `CoroSlabPool`.
- **`CompletionTicket`**: Parked coroutine slots match on `{CompletionKind kind, u64 match_key}`, unifying `IrqFired` (`match_key = irq_vector`) and nested sub-RPC `RpcResponse` (`match_key = sub_correlation_id`) on a single `EventRing`.

## Alternatives considered

- **Dedicated syscalls for IRQ binding, IRQ acknowledgement, and cross-process capability seeding (`ring_bind_irq`, `ring_ack_irq`, `cap_seed_process`)**: Rejected because adding per-primitive syscalls recreates the legacy syscall explosion and prevents batching `HwTokenOp::Ack` alongside RPC `Reply` descriptors in one `ring_enter` transition.
- **Trusting `SharedRingPage::cq_ctrl.tail` during hard-IRQ CQE push**: Rejected because Ring 3 maps `SharedRingPage` read-write; keeping `kernel_cq_tail` authoritative under `RingRuntime::cq_lock` guarantees out-of-bounds immunity even if user space overwrites `cq_ctrl` mid-interrupt.
- **Acquiring `KernelRingEngine::m_lock` inside `RingEnterOptions::Wait` or `on_hw_interrupt`**: Rejected because `m_lock` is a sleeping `Mutex` (illegal in `L1` hard-IRQ context and a serialization bottleneck if held across thread sleep).

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Legacy handle coexistence boundary | 1. Single isolated `cap_import` bridge syscall + in-band `PayloadMode::CapTransfer` & SQE `HwTokenOp`; 2. Dedicated syscalls per primitive (`cap_grant`, `ring_bind_irq`, `ring_ack_irq`) | Option 1 (keep core 4-syscall ABI pure and batchable) | | Option 1 (2026-12-20) |
| Per-ring CQ synchronization & IRQ delivery | 1. Per-ring leaf IRQ-safe `SpinLock` + kernel-authoritative `kernel_cq_tail` + per-ring `sync::Event`; 2. Global engine spinlock across all tables and rings | Option 1 (strict `m_lock -> L1 -> L2 -> L3` order, independent per-ring wakeups) | | Option 1 (2026-12-20) |

## Testing and verification

- Host unit tests (`event-ring-tests`, `svc-coro-tests`) covering `PayloadMode::CapTransfer` across requests/replies, `Protocol<Methods...>` multi-method dispatch, nested `co_await ctx.call<M>(...)` sub-RPCs, and `CompletionTicket` IRQ/RPC multiplexing.
- In-kernel `ktest` (`EventRing.*`) covering $O(1)$ domain binding and automatic teardown, physical `ours::irq` line `Oneshot` binding/masking/`Ack` unmasking via SQEs (`irq::handle_irq_for_test`), virtual `HwToken` triggering, and cross-thread `RingEnterOptions::Wait` blocking wakeup.
- Dual-image QEMU boot (`dbg` and `rel`) running standalone Ring-3 child service `//system/service/kv_vault` across spawn, `ring_enter(Wait)`, multi-method RPC + `CapTransfer` + IRQ `co_await`, `task_kill`, and crash-only hot-respawn onto surviving `EventRing` + `StateVault`.
- Host and in-kernel benchmarks (`//benches/system/lib/event_ring` and `//benches/kernel/ipc`) analyzed with `python3 scripts/perf_stats.py` into `docs/perf/261220/event-ring-ipc.md`.

## Open questions

- None; all architectural choices for Phase 2 are decided.
