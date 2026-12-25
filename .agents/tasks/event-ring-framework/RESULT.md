# event-ring-framework: unified capability-actor framework, Ring-3 kv_vault service, and 6-scenario IPC benchmarks

**Date**: 2026-12-20

## Delivered

- **Phase 1 Foundation (`8f1c673dc`, `570733eda`, `8ebcdf868`, `463c1af83`)**:
  - Header-only generational ECS capability and quota engine (`//kernel/lib/ecs_cap`), lock-free SPSC `EventRing` (`SharedRingPage`, `MappedRingEndpoint`, `FrameSliceDesc`), zero-heap stackless C++20 `CoroServiceHost` + crash-only `StateVault` (`//system/lib/svc_coro`), and `KernelRingEngine` with 4 core vDSO syscalls (`ring_create`, `ring_enter`, `cap_attenuate`, `cap_revoke`).
- **Phase 2 Stage 1 (`d2af1f05b`) — Unified Zero-Patch Framework & Per-Ring Concurrency**:
  - Generalized in-band capability delegation (`PayloadMode::CapTransfer`, 32-byte `CapTransferDesc`) across `Send`, `OneWay`, and `Reply` with atomic full-CQ rollback.
  - Variadic `consteval` ordinal-checked `Protocol<Methods...>` dispatch and unified `CompletionTicket` coroutine suspension (`wait_for_irq`, `wait_and_ack_irq`, nested `ctx.call<SubMethod>`).
  - $O(1)$ `ProcessDispatcher::m_sandbox_token` + `finish_dead_transition()` teardown hook, per-ring leaf IRQ-safe `SpinLock` (`cq_lock`), kernel-authoritative `kernel_cq_tail`, and `sync::Event` blocking `RingEnterOptions::Wait`.
- **Phase 2 Stage 2 (`6b0b758ba`) — Coexistence Bridge, Direct `HwToken` Hard/Virtual IRQ Actor, and Ring-3 `kv_vault` Service**:
  - Single isolated coexistence bridge syscall `cap_import` (`kernel/lib/syscall/src/event_ring_bridge.cpp`) importing bootstrap `EventRing` VMOs, `FrameObject` VMOs, physical `RsrcKind::Irq` lines, and virtual `HwToken`s without polluting core syscalls with legacy `HandleTable` types.
  - `PrimitiveKind::HwToken` (`HwTokenRuntime`) attached directly to `ours::irq` (`RegistrationOptions::Oneshot`) delivering `CompletionKind::IrqFired` under `L1 -> L2 -> L3` hard-IRQ context and handling `HwTokenOp::{Bind, Ack, Unbind, Trigger}` via batched SQEs (`0` dedicated IRQ syscalls).
  - SPSC `RingMeta::receiver` separation from `RingMeta::owner` so in-band `CapTransfer`/`FrameSlice` targets the active consumer domain across crash hot-respawns.
  - Standalone Ring-3 executable `//system/service/kv_vault` packaged in both `dev` and `dev.dbg_1` bootfs images and verified end-to-end across process kill and hot-respawn.
- **Phase 2 Stage 3 (current commit) — 6-Scenario Real-Component Benchmarks, $O(1)$ Bitmask & Leaf-Quota Upgrade, and Performance Report**:
  - Host bare-metal 6-scenario benchmark `//benches/system/lib/event_ring:event-ring-ipc-bench` (real `loop::Loop` + `server::ProtocolServer` + `wire` + bound `Interrupt` vs `SharedRingPage` + `CapTable`/`QuotaLedger` + `CoroServiceHost`) and in-kernel real-dispatcher 6-scenario benchmark `//benches/kernel/ipc:ipc-bench` (`ipc.bench`: real `HandleTable` + `ChannelDispatcher`/`MessagePacket` + `UserInPtr`/`UserOutPtr` + `PortDispatcher`/`PortObserver` + `VirtualInterruptDispatcher` vs `KernelRingEngine` + `MappedRingEndpoint` + `CoroServiceHost`).
  - Root-cause Stage 2 optimization across `QuotaLedger`, `CapTable`, `SoaObjectPool`, `KernelRingEngine::revoke_cap`, `CoroSlabPool`, and `CoroServiceHost`: 64-bit word occupancy bitmasks (`std::countr_zero`), $O(1)$ leaf-session quota revocation/reclamation (`try_reclaim_leaf` + `insert_reclaiming`), and zero-copy initial CQE pointer binding (`11.83x` faster session lifecycle in-kernel, `6.46x` faster on host).
  - Raw CSV samples (`docs/perf/261220/event-ring-ipc/{kernel,host}-{baseline,stage-1,stage-2}.csv`) and `scripts/perf_stats.py` performance report `docs/perf/261220/event-ring-ipc.md`.

## Verification

- **4-Gate Boot & Test Verification (`boot_check.py --no-build`)**:
  - `dbg` QEMU boot (`dev.dbg_1`): clean boot to shell prompt, all shell tests passing (including multi-process `kv_vault` RPC, `CapTransfer`, `HwToken` IRQ `co_await`, `task_kill`, and crash-only `StateVault` hot-respawn).
  - `rel` QEMU boot (`dev`): clean boot to shell prompt, all release shell tests passing.
  - `host-tests`: all `189` host unit-test suites passing (including `ecs_cap`, `event_ring`, `svc_coro`).
  - `ktest`: all `148` in-kernel test suites passing (including physical `ISA_IRQ_SERIAL2` / `GSI 3` Oneshot `HwToken` delivery, `RingEnterOptions::Wait`, and cascading revocation in `event_ring.test`).
- **6-Scenario Quantitative Benchmarks (`docs/perf/261220/event-ring-ipc.md`)**:
  - In-kernel deterministic QEMU `-icount shift=0,sleep=off` (`1 ns == 1 guest instruction`, `n = 10` rounds, `kernel-baseline.csv` vs `kernel-stage-2.csv`):
    - `1-msg-rtt`: `8,127 -> 3,697` inst/op (`2.20x` faster, `8.00 -> 2.00` calls/op, `5.00 -> 0` heap allocs/op).
    - `16-batch-rtt`: `6,690 -> 2,121` inst/op (`3.15x` faster, `6.12 -> 0.12` calls/op, `5.00 -> 0` heap allocs/op).
    - `32-client-fan-in`: `7,754 -> 2,124` inst/op (`3.65x` faster, `8.06 -> 0.12` calls/op, `32,048 -> 6,784 B` = `4.72x` smaller kernel footprint).
    - `4k-payload-rpc`: `14,548 -> 8,189` inst/op (`1.78x` faster, `6.00 -> 3.00` calls/op, `5.00 -> 0` heap allocs/op).
    - `irq-wakeup-ack-rpc`: `9,969 -> 6,422` inst/op (`1.55x` faster, `9.00 -> 3.00` calls/op, `5.00 -> 0` heap allocs/op).
    - `32-session-lifecycle`: `7,533 -> 2,365` inst/op (`3.19x` faster, `5.03 -> 2.00` calls/op, `4.00 -> 0` heap allocs/op, `4.72x` smaller kernel footprint).
  - Bare-metal macOS host library benchmark (`n = 30` interleaved rounds, `host-baseline.csv` vs `host-stage-2.csv`): `29.2 ns` (`1-msg-rtt`), `21.3 ns` (`16-batch-rtt`, `1.37x`–`1.54x`), `21.2 ns` (`32-client-fan-in`, `1.99x`–`2.53x`), `508.4 ns` (`4k-payload-rpc`, `1.26x`–`1.35x`), `18.9 ns` (`32-session-lifecycle`, `1.01x`–`1.08x`), and `55.3 ns` vs `36.3 ns` (`0.66x`–`0.72x`) on `irq-wakeup-ack-rpc` when simulated vDSO transition cost is `0 ns` (turning into `1.55x` net speedup once real in-kernel dispatcher cost is included).
  - Multi-core physical bare-metal SMP `SYSCALL`/`SYSRET` latency: not measured (requires bare-metal x86-64 test rig outside QEMU).

## Deviations from the design

- **Expanded Stage 3 from 3 synthetic microbenchmarks to 6 real-component end-to-end scenarios + Stage 2 $O(1)$ bitmask/leaf-quota upgrade**: per the user's mainline merge-gate requirement, Stage 3 added `4k-payload-rpc`, `irq-wakeup-ack-rpc`, and `32-session-lifecycle` against the unmodified `loop` + `server` + `wire` and `ChannelDispatcher` + `PortDispatcher` + `VirtualInterruptDispatcher` implementations. When `32-session-lifecycle` exposed $O(N)$ linear scans and eager 32-domain sweeps in Stage 1 (`27,973` vs `7,533` inst/op), we upgraded `ecs_cap` and `svc_coro` to 64-bit word occupancy bitmasks and $O(1)$ leaf-quota reclamation (`2,365` inst/op, `3.19x` faster than baseline).
- **In-kernel benchmark file naming**: named `benches/kernel/ipc/ipc_bench.cpp` (registering console command `ipc.bench`) instead of `event_ring_bench.cpp` to match `benches/kernel/mm` and `benches/kernel/sched` command naming conventions.

## Found along the way

- **`ChannelDispatcher` + `wire` cannot carry a 4,096-byte page in a single message**: `ours::CHANNEL_MAX_MSG_BYTES` is `4096` (`system/public/ours/channel.hpp:20`) and `wire::HEADER_SIZE` is `16` (`system/lib/wire/include/wire/wire.hpp:97`), capping any single `wire` RPC payload at `4,080` bytes (`4096 + 16 -> Status::OutOfRange`), whereas `EventRing`'s `FrameSlice` borrows full `4 KiB` or multi-page VMO ranges zero-copy in one 64-byte SQE.
- **`loop::Loop::run` drops `PacketType::Interrupt` packets (`system/lib/loop/src/loop.cpp:142`)**: traditional drivers cannot multiplex bound interrupts and `ProtocolServer` channels onto the same `loop::Loop` port (`virtio-blk` currently blocks its single thread in `interrupt_wait` with `MAX_INFLIGHT = 1`, or must poll a second `BindToInterrupt` port), whereas `CoroServiceHost` multiplexes `RpcRequest`, `IrqFired`, `RpcResponse`, and `BadgeRevoked` on one `EventRing`.

## Not done

- Migrating existing legacy Ring-3 production drivers and services (`virtio-blk`, `fs-memfs`, `loader`) off `Channel` + `Port` + `Interrupt` onto `EventRing` + `HwToken` + `CoroServiceHost` and deleting `event_ring_bridge.cpp` (`cap_import`) once root bootstrap mints native `CapToken`s directly (recorded as follow-up mainline migration scope in `.agents/tasks/event-ring-framework/DESIGN.md` and `docs/perf/261220/event-ring-ipc.md`).
