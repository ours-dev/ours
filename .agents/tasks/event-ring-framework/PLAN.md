# event-ring-framework: staged plan for unified capability-actor framework, multi-process service, and benchmarks

**Date**: 2026-12-20
**Status**: Implemented

## Request

Eliminate Phase 1 MVP compromises by abstracting `EventRing` into a unified zero-patch capability-actor framework (`Capability::kind` SQE dispatch for `EventRing` and `HwToken`, generalized in-band `PayloadMode::CapTransfer`, $O(1)$ `ProcessDispatcher` sandbox binding with per-ring leaf IRQ-safe `SpinLock` and `RingEnterOptions::Wait`, and variadic `Protocol<Methods...>` + `CompletionTicket` coroutines), migrate and verify a real multi-process Ring-3 service (`//system/service/kv_vault`) with direct physical/virtual IRQ handling across both `dbg` and `rel` QEMU boots, and publish reproducible IPC/dispatch microbenchmarks in `docs/perf/261220/event-ring-ipc.md`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Stage decomposition | 1. Three verified commits: (1) Unified framework & $O(1)$ per-ring concurrency, (2) `cap_import` bridge + `HwToken` hard/virtual IRQ actor + standalone Ring-3 multi-process service, (3) Microbenchmarks & `docs/perf/` report; 2. Monolithic unverified patch | Option 1 (one self-contained, dual-image boot-verified commit per stage) | | Option 1 (2026-12-20) |

## Steps

1. **Stage 1 — Unified Zero-Patch Framework & Per-Ring Concurrency**:
   - Extend `system/public/ours/event_ring.hpp` (`RingEnterOptions::Wait`) and `system/lib/event_ring` (`PayloadMode::CapTransfer`, `CapTransferDesc`, `HwTokenOp`, `HwBindPayload`, and unified delegation in `RingRouter`).
   - Upgrade `system/lib/svc_coro` with `consteval` collision-checked `Protocol<Methods...>` variadic dispatch and unified `CompletionTicket` coroutine suspension (`wait_for_irq`, `wait_and_ack_irq`, nested `call<Method>`, and `request_cqe()`).
   - Add opaque $O(1)$ `m_sandbox_token` and `set_sandbox_teardown_hook` on `ProcessDispatcher` (`finish_dead_transition()`), and refactor `KernelRingEngine` to use per-ring leaf IRQ-safe `SpinLock`s, kernel-authoritative `kernel_cq_tail`, `sync::Event` blocking `RingEnterOptions::Wait`, and `PayloadMode::CapTransfer`.
   - Verify all host tests, `ktest`, and dual-image QEMU boots (`dbg` + `rel`), then commit Stage 1.
2. **Stage 2 — Coexistence Bridge, Direct `HwToken` Hard/Virtual IRQ Actor, and Multi-Process Ring-3 Service**:
   - Add the single isolated bridge syscall `cap_import` (`system/public/ours/syscalls/event_ring.gni` and `kernel/lib/syscall/src/event_ring_bridge.cpp`) importing bootstrap `EventRing` VMOs, `FrameObject` VMOs, physical `RsrcKind::Irq` lines, and virtual `HwToken`s.
   - Implement `PrimitiveKind::HwToken` inside `KernelRingEngine` attached directly to `ours::irq` (`RegistrationOptions::Oneshot`), delivering `CompletionKind::IrqFired` under `L1 -> L2 -> L3` into pinned `SharedRingPage` CQs, waking `ring_enter(Wait)`, and handling `HwTokenOp::Bind` / `Ack` (`irq::finalize_oneshot`) / `Unbind` / `Trigger` via SQEs.
   - Implement standalone Ring-3 executable `//system/service/kv_vault` packaged in both `dev` and `dev.dbg_1`, and verify cross-process RPCs, in-band `CapTransfer`, `HwToken` IRQ `co_await`, `task_kill` domain reclamation, and hot-respawn onto surviving `EventRing` + `StateVault` in `shell_tests.cpp` and `kernel/tests/event_ring_test.cpp`.
   - Verify dual-image QEMU boots (`dbg` + `rel`), host tests, and `ktest`, then commit Stage 2.
3. **Stage 3 — 6-Scenario Real-Component Benchmarks, $O(1)$ Bitmask/Leaf-Quota Upgrade, and `docs/perf/261220/event-ring-ipc.md`**:
   - Add host benchmark `//benches/system/lib/event_ring:event-ring-ipc-bench` and in-kernel benchmark `//benches/kernel/ipc:ipc-bench` comparing the real traditional 3-component stack (`Channel` + `Port` + `Interrupt` with `loop::Loop` + `server::ProtocolServer` + `wire` and `ChannelDispatcher` + `PortDispatcher` + `VirtualInterruptDispatcher`) vs `EventRing` + badged ECS capabilities + `CoroServiceHost` across 6 scenarios (`1-msg-rtt`, `16-batch-rtt`, `32-client-fan-in`, `4k-payload-rpc`, `irq-wakeup-ack-rpc`, `32-session-lifecycle`), and upgrade `ecs_cap` + `svc_coro` to $O(1)$ 64-bit word occupancy bitmasks and $O(1)$ leaf-session quota reclamation.
   - Capture raw CSV samples in `docs/perf/261220/event-ring-ipc/`, compute statistics exclusively via `python3 scripts/perf_stats.py`, write `docs/perf/261220/event-ring-ipc.md` and `.agents/tasks/event-ring-framework/RESULT.md`, verify `lint_docs.py` + `boot_check.py`, and commit Stage 3.

## Files

- `.agents/tasks/event-ring-framework/DESIGN.md` — unified capability-actor framework design.
- `.agents/tasks/event-ring-framework/PLAN.md` — 3-stage execution and verification plan.
- `.agents/tasks/event-ring-framework/RESULT.md` — final verification and benchmark summary (created in Stage 3).
- `system/public/ours/event_ring.hpp` and `system/public/ours/syscalls/event_ring.gni` — `RingEnterOptions::Wait`, `HW_TOKEN_VIRTUAL`, and isolated `cap_import` bridge declaration.
- `system/lib/event_ring/include/event_ring/{descriptor.hpp,router.hpp,mapped_ring.hpp}` and `system/lib/event_ring/tests/event_ring_test.cpp` — `PayloadMode::CapTransfer`, `CapTransferDesc`, `HwTokenOp` SQE builders, and host unit tests.
- `kernel/lib/ecs_cap/include/ecs_cap/{quota_pool.hpp,capability.hpp,soa_pool.hpp}` — $O(1)$ 64-bit word occupancy bitmasks, child-count tracking, and $O(1)$ leaf-session quota reclamation (`try_reclaim_leaf`, `insert_reclaiming`).
- `system/lib/svc_coro/include/svc_coro/{contract.hpp,coro_host.hpp}` and `system/lib/svc_coro/tests/svc_coro_test.cpp` — `Protocol<Methods...>`, `CompletionTicket`, nested `ctx.call<M>`, $O(1)$ bitmask slab/slot dispatch, zero-copy CQE pointer binding, and host unit tests.
- `kernel/object/include/ours/object/process_dispatcher.hpp` and `kernel/object/process_dispatcher.cpp` — $O(1)$ `m_sandbox_token` storage and `finish_dead_transition()` teardown hook.
- `kernel/lib/event_ring_k/include/event_ring_k/engine.hpp` and `kernel/lib/event_ring_k/src/engine.cpp` — $O(1)$ domain lookup, per-ring leaf `SpinLock` + `kernel_cq_tail` + `sync::Event` blocking wait, `PayloadMode::CapTransfer`, `HwTokenRuntime` `ours::irq` Oneshot actor, and $O(1)$ leaf-session `revoke_cap`.
- `kernel/lib/syscall/BUILD.gn`, `kernel/lib/syscall/include/syscall/handlers.hpp`, `kernel/lib/syscall/src/event_ring.cpp`, and `kernel/lib/syscall/src/event_ring_bridge.cpp` — `RingEnterOptions::Wait` support and isolated `cap_import` handler.
- `system/service/kv_vault/{BUILD.gn,kv_vault_protocol.hpp,main.cpp}`, `kernel/products/image/dev/BUILD.gn`, `kernel/products/image/dev.dbg_1/BUILD.gn`, `system/app/shell/BUILD.gn`, and `system/app/shell/shell_tests.cpp` — standalone multi-process Ring-3 service and end-to-end crash/hot-respawn + IRQ verification.
- `kernel/tests/event_ring_test.cpp` — in-kernel physical/virtual `HwToken` IRQ + blocking `RingEnterOptions::Wait` + `CapTransfer` tests.
- `benches/BUILD.gn`, `benches/system/lib/event_ring/{BUILD.gn,event_ring_ipc_bench.cpp}`, `benches/kernel/BUILD.gn`, `benches/kernel/ipc/{BUILD.gn,ipc_bench.cpp}`, `docs/perf/261220/event-ring-ipc.md`, and `docs/perf/261220/event-ring-ipc/*.csv` — 6-scenario benchmarks, raw samples, and `perf_stats.py` report.

## Test plan

- `python3 scripts/lint_docs.py .agents/tasks/event-ring-framework/DESIGN.md .agents/tasks/event-ring-framework/PLAN.md` reports zero violations.
- After each of Stage 1, Stage 2, and Stage 3:
  - `python3 scripts/format_cpp.py` and `python3 scripts/format_gn.py` pass cleanly on all modified files.
  - `python3 .agents/skills/verify/scripts/boot_check.py --no-build` (after building all kernel images, host tests, and benches via `ninja`) passes all 4 gates (`dbg`, `rel`, `host-tests`, `ktest`) with zero errors.
  - `python3 scripts/perf_stats.py` generates every statistical table in `docs/perf/261220/event-ring-ipc.md`, and `python3 scripts/lint_docs.py docs/perf/261220/event-ring-ipc.md .agents/tasks/event-ring-framework/RESULT.md` reports zero violations.
