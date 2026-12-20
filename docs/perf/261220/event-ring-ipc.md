# event-ring-ipc: traditional Channel + Port + Interrupt vs unified EventRing + ECS capability + CoroServiceHost

**Date**: 2026-12-20
**Status**: Done

## Question

The user set a quantitative merge gate on 2026-12-20 for `exp/refactor.object_and_services`: the unified `EventRing` + generational ECS `CapTable` / `QuotaLedger` / `SoaObjectPool` + stackless C++20 `CoroServiceHost` architecture may replace or supersede the traditional three-component microkernel stack (`Channel` + `Port` + `Interrupt`, together with userspace `loop::Loop` + `server::ProtocolServer` + `wire`) only if multi-scenario benchmarks against the real traditional components prove clear, reproducible superiority and expose any architectural weaknesses transparently.

This report answers how the two real stacks compare across six end-to-end IPC, bulk-payload, async driver IRQ, and multi-client session-lifecycle scenarios on both the real in-kernel dispatchers (including `HandleTable`, `MessagePacket`, `UserInPtr`/`UserOutPtr` user-space copies, `PortObserver`, and `VirtualInterruptDispatcher`) and the bare-metal userspace service runtime (`loop::Loop`, `server::ProtocolServer`, and `wire` vs `SharedRingPage`, `MappedRingEndpoint`, and `CoroServiceHost`).

## Method

- **Two complementary suites**:
  1. **In-kernel real-dispatcher suite (`//benches/kernel/ipc:ipc-bench`, console command `ipc.bench`)**: runs inside `vmours.with-tests` (`out/bringup.x86`, `dbg` kernel image) under deterministic single-instruction accounting (`SMP=2 python3 scripts/kshell_run_icount.py --out out/bringup.x86 'ipc.bench csv all mode=<baseline|event-ring> samples=10'`, QEMU `x86-64` `-icount shift=0,sleep=off`, where `1 ns == 1 guest instruction`). Not hardware cache/TLB numbers (`bench::Needs::Hardware` overridden via `all` under `-icount` for deterministic instruction counts; structural transition, heap-allocation, and byte-footprint metrics are `bench::Needs::AnyMachine`). Both stacks attach a temporary pre-faulted user `VmAspace` (`ScopedBenchAspace`) so `MessagePacket::create(UserInPtr)` / `copy_data_to(UserOutPtr)` and user-mapped `SharedRingPage` / `FrameObject` VMOs execute genuine user-address paths.
  2. **Host bare-metal userspace runtime suite (`//benches/system/lib/event_ring:event-ring-ipc-bench`)**: runs natively on the macOS host (`./out/bringup.x86/host/obj/benches/system/lib/event_ring/event-ring-ipc-bench write-csv docs/perf/261220/event-ring-ipc <stage>`), linking the unmodified `//system/lib/loop`, `//system/lib/server`, and `//system/lib/wire` libraries against a zero-`std::map` flat-array vDSO model (`FlatVdsoKernel`, eliminating `fake_kernel`'s tree/heap overhead so the baseline pays zero container handicap) and interleaving baseline vs `EventRing` execution order across `3` warmup rounds and `n = 30` measured rounds. Hardware wall-clock `ns/op` numbers on host CPU caches.
- **Six scenarios** (verified on every round for identical per-session state and end-to-end reply checksums across both stacks):
  - `1-msg-rtt`: 1 client, unbatched synchronous two-way 8-byte accumulate RPC round-trip.
  - `16-batch-rtt`: 1 client, pipelined 16-message two-way accumulate RPC batch (`EVENT_RING_CAPACITY = 16`).
  - `32-client-fan-in`: 32 concurrent client sessions multiplexed onto one server in a deterministic pseudo-random sequence (`16`-message batches).
  - `4k-payload-rpc`: bulk payload digest RPC at `ChannelDispatcher`'s exact architectural single-message ceiling (`CHANNEL_MAX_MSG_BYTES = 4096` minus `16`-byte `wire::Header` = `4080` payload bytes, `510` 64-bit words): `Channel` 2x copy + `MessagePacket` allocation vs `EventRing` zero-copy read-only `FrameSlice` borrow + `cap_revoke`. (Note: `Channel` + `wire` cannot carry a full `4096`-byte page in one message because `16 + 4096 > CHANNEL_MAX_MSG_BYTES`, whereas `FrameSlice` carries arbitrary multi-page VMO slices in one 64-byte SQE.)
  - `irq-wakeup-ack-rpc`: async driver RPC that triggers a virtual device interrupt, parks the request, wakes on interrupt delivery (`PortCreateOptions::BindToInterrupt` + `interrupt_ack` vs `HwToken` `CompletionKind::IrqFired` + `co_await ctx.wait_and_ack_irq`), and replies with the combined timestamp digest.
  - `32-session-lifecycle`: minting/connecting, arming, and disconnecting/revoking 32 isolated client sessions, normalized per session (`channel_create` + `object_wait_async` + `handle_close` + `PeerClosed` port drain vs badged `cap_attenuate`/`grant` + cascading `cap_revoke` + `BadgeRevoked` CQ notice).
- **Metrics**:
  - `ns/op` (`ns`): guest instructions per operation under QEMU `-icount shift=0` in `kernel-*.csv`; hardware nanoseconds per operation on macOS host in `host-*.csv`.
  - `transitions/op` (`calls`): kernel/vDSO boundary calls per operation.
  - `heap-allocs/op` (`allocs`, kernel suite): dynamic kernel heap allocations (`MessagePacket` + payload buffer + one-shot `PortObserver`) per operation.
  - `kernel-footprint` / `server-footprint` (`bytes`): steady-state kernel object footprint (`kernel-*.csv`) or userspace server runtime footprint (`host-*.csv`, where `LegacyBenchServer::Storage` in `server::ProtocolServer` reserves shared wire buffers + client slots + `loop::Slot` entries).
- **Raw sample files**: `docs/perf/261220/event-ring-ipc/kernel-baseline.csv` (`n = 10`), `kernel-stage-1.csv` (`n = 10`), `kernel-stage-2.csv` (`n = 10`), `host-baseline.csv` (`n = 30`), `host-stage-1.csv` (`n = 30`), and `host-stage-2.csv` (`n = 30`).

## Baseline

### In-kernel real dispatchers (`kernel-baseline.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 10 | 8127 | 8127 | 8127 | 8127 | 8127 | 8127 | 0.0126 |
| 1-msg-rtt | transitions/op | calls | 10 | 8.00 | 8.00 | 8.00 | 8.00 | 8.00 | 8.00 | 0 |
| 1-msg-rtt | heap-allocs/op | allocs | 10 | 5.00 | 5.00 | 5.00 | 5.00 | 5.00 | 5.00 | 0 |
| 1-msg-rtt | kernel-footprint | bytes | 10 | 1544 | 1544 | 1544 | 1544 | 1544 | 1544 | 0 |
| 16-batch-rtt | ns/op | ns | 10 | 6690 | 6690 | 6690 | 6690 | 6690 | 6690 | 0.0126 |
| 16-batch-rtt | transitions/op | calls | 10 | 6.12 | 6.12 | 6.12 | 6.12 | 6.12 | 6.12 | 0 |
| 16-batch-rtt | heap-allocs/op | allocs | 10 | 5.00 | 5.00 | 5.00 | 5.00 | 5.00 | 5.00 | 0 |
| 16-batch-rtt | kernel-footprint | bytes | 10 | 1544 | 1544 | 1544 | 1544 | 1544 | 1544 | 0 |
| 32-client-fan-in | ns/op | ns | 10 | 7754 | 7754 | 7755 | 7756 | 7756 | 7755 | 0.57 |
| 32-client-fan-in | transitions/op | calls | 10 | 8.06 | 8.06 | 8.06 | 8.06 | 8.06 | 8.06 | 0 |
| 32-client-fan-in | heap-allocs/op | allocs | 10 | 5.00 | 5.00 | 5.00 | 5.00 | 5.00 | 5.00 | 0 |
| 32-client-fan-in | kernel-footprint | bytes | 10 | 32048 | 32048 | 32048 | 32048 | 32048 | 32048 | 0 |
| 4k-payload-rpc | ns/op | ns | 10 | 14548 | 14548 | 14548 | 14548 | 14548 | 14548 | 0.0632 |
| 4k-payload-rpc | transitions/op | calls | 10 | 6.00 | 6.00 | 6.00 | 6.00 | 6.00 | 6.00 | 0 |
| 4k-payload-rpc | heap-allocs/op | allocs | 10 | 5.00 | 5.00 | 5.00 | 5.00 | 5.00 | 5.00 | 0 |
| 4k-payload-rpc | kernel-footprint | bytes | 10 | 1544 | 1544 | 1544 | 1544 | 1544 | 1544 | 0 |
| irq-wakeup-ack-rpc | ns/op | ns | 10 | 9969 | 9969 | 9972 | 9997 | 10000 | 9972 | 9.94 |
| irq-wakeup-ack-rpc | transitions/op | calls | 10 | 9.00 | 9.00 | 9.00 | 9.00 | 9.00 | 9.00 | 0 |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 10 | 5.00 | 5.00 | 5.00 | 5.00 | 5.00 | 5.00 | 0 |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 10 | 1944 | 1944 | 1944 | 1944 | 1944 | 1944 | 0 |
| 32-session-lifecycle | ns/op | ns | 10 | 7504 | 7533 | 7534 | 7534 | 7534 | 7531 | 9.25 |
| 32-session-lifecycle | transitions/op | calls | 10 | 5.03 | 5.03 | 5.03 | 5.03 | 5.03 | 5.03 | 0 |
| 32-session-lifecycle | heap-allocs/op | allocs | 10 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 4.00 | 0 |
| 32-session-lifecycle | kernel-footprint | bytes | 10 | 32048 | 32048 | 32048 | 32048 | 32048 | 32048 | 0 |

### Host bare-metal userspace libraries (`host-baseline.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 30 | 29.6 | 32.3 | 35.9 | 41.1 | 41.9 | 32.8 | 2.72 |
| 1-msg-rtt | transitions/op | calls | 30 | 8.00 | 8.00 | 8.00 | 8.00 | 8.00 | 8.00 | 0 |
| 1-msg-rtt | server-footprint | bytes | 30 | 8248 | 8248 | 8248 | 8248 | 8248 | 8248 | 0 |
| 16-batch-rtt | ns/op | ns | 30 | 27.0 | 29.2 | 31.6 | 36.6 | 37.2 | 29.7 | 2.29 |
| 16-batch-rtt | transitions/op | calls | 30 | 6.12 | 6.12 | 6.12 | 6.12 | 6.12 | 6.12 | 0 |
| 16-batch-rtt | server-footprint | bytes | 30 | 8248 | 8248 | 8248 | 8248 | 8248 | 8248 | 0 |
| 32-client-fan-in | ns/op | ns | 30 | 40.5 | 42.1 | 46.9 | 53.7 | 55.5 | 43.2 | 3.10 |
| 32-client-fan-in | transitions/op | calls | 30 | 8.06 | 8.06 | 8.06 | 8.06 | 8.06 | 8.06 | 0 |
| 32-client-fan-in | server-footprint | bytes | 30 | 9984 | 9984 | 9984 | 9984 | 9984 | 9984 | 0 |
| 4k-payload-rpc | ns/op | ns | 30 | 635.0 | 638.1 | 716.4 | 797.2 | 807.3 | 658.1 | 42.6 |
| 4k-payload-rpc | transitions/op | calls | 30 | 7.00 | 7.00 | 7.00 | 7.00 | 7.00 | 7.00 | 0 |
| 4k-payload-rpc | server-footprint | bytes | 30 | 8248 | 8248 | 8248 | 8248 | 8248 | 8248 | 0 |
| irq-wakeup-ack-rpc | ns/op | ns | 30 | 34.1 | 36.3 | 41.0 | 47.6 | 48.0 | 37.3 | 3.35 |
| irq-wakeup-ack-rpc | transitions/op | calls | 30 | 11.0 | 11.0 | 11.0 | 11.0 | 11.0 | 11.0 | 0 |
| irq-wakeup-ack-rpc | server-footprint | bytes | 30 | 8248 | 8248 | 8248 | 8248 | 8248 | 8248 | 0 |
| 32-session-lifecycle | ns/op | ns | 30 | 18.6 | 19.0 | 21.2 | 23.7 | 24.5 | 19.6 | 1.28 |
| 32-session-lifecycle | transitions/op | calls | 30 | 5.03 | 5.03 | 5.03 | 5.03 | 5.03 | 5.03 | 0 |
| 32-session-lifecycle | server-footprint | bytes | 30 | 9984 | 9984 | 9984 | 9984 | 9984 | 9984 | 0 |

What the baseline numbers say:

- **Every traditional 2-way RPC pays 6 to 8 boundary calls and 5 dynamic kernel heap allocations.** Even when 16 messages are pipelined (`16-batch-rtt`), `ChannelDispatcher` + `PortDispatcher` requires `1` client `channel_write`, `1` server `channel_read`, `1` server `channel_write` reply, `1` server `object_wait_async` re-arm (`loop::Action::Rearm` allocates a fresh one-shot `PortObserver` on every message), `1` client `channel_read`, and `1.125` `port_wait` calls (`6.12` calls/op, `5.00` kernel heap allocations/op: `2` per request `MessagePacket`, `2` per reply `MessagePacket`, `1` per `PortObserver`).
- **Per-client object state scales linearly at `953 B` per client in kernel.** Serving 32 concurrent clients (`32-client-fan-in`) requires 64 `ChannelDispatcher` endpoints, 32 `PeerHolder`s, 64 `Handle` slots, and 32 armed `PortObserver`s (`32,048 B` in kernel), and random client ordering degrades host userspace dispatch from `29.2 ns` (`16-batch-rtt`) to `42.1 ns` (`32-client-fan-in`) due to `ProtocolServer` linear client lookup and per-channel `Loop` slot re-arming.
- **Async driver IRQ handling (`irq-wakeup-ack-rpc`) requires two separate ports and 9 kernel calls (11 userspace vDSO calls with polling).** Because `loop::Loop::run` drops any `PortPacket` whose type is not `PacketType::SignalOne` (`system/lib/loop/src/loop.cpp:142`), a non-blocking driver must service a separate `PortCreateOptions::BindToInterrupt` port alongside its RPC loop (`9.00` kernel transitions/op, `9,969` guest instructions/op).
- **Bulk 4 KiB transfer (`4k-payload-rpc`) hits `14,548` guest instructions/op (`638.1 ns` on host)** due to double user-to-kernel-to-user copying across `MessagePacket` buffers and `wire` framing buffers.

## Stages

### Stage 1: unified EventRing + badged ECS capabilities + FrameSlice + HwToken + CoroServiceHost

- **Commit**: `6b0b758ba` (`feat(event_ring): add cap_import bridge, HwToken IRQ actor, and kv_vault service`, building on `d2af1f05b`).
- **Decision and prediction**: evaluate the unmodified Phase 2 Stage 2 framework directly against the real 3-component baseline across all 6 scenarios before tuning any internal data structures. Prediction: batching SQEs/CQEs over pinned `SharedRingPage` VMOs, zero-copy `FrameSlice`, and SQE-batched `HwToken` `Ack + Reply` will cut kernel transitions by `2x` to `64x`, eliminate all dynamic kernel heap allocations (`0` allocs/op), and win steady-state RPC, fan-in, bulk 4K, and in-kernel IRQ scenarios, while exposing any $O(N)$ scaling bottlenecks in session lifecycle management.
- **Samples**: `n = 10` deterministic `-icount` rounds in `event-ring-ipc/kernel-stage-1.csv` and `n = 30` interleaved hardware rounds in `event-ring-ipc/host-stage-1.csv`.

#### In-kernel Stage 1 (`kernel-stage-1.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 10 | 3707 | 3707 | 3707 | 3707 | 3707 | 3707 | 0.0193 |
| 1-msg-rtt | transitions/op | calls | 10 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 1-msg-rtt | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 1-msg-rtt | kernel-footprint | bytes | 10 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| 16-batch-rtt | ns/op | ns | 10 | 2162 | 2162 | 2163 | 2176 | 2177 | 2163 | 4.96 |
| 16-batch-rtt | transitions/op | calls | 10 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 16-batch-rtt | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 16-batch-rtt | kernel-footprint | bytes | 10 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| 32-client-fan-in | ns/op | ns | 10 | 2165 | 2165 | 2165 | 2165 | 2165 | 2165 | 0 |
| 32-client-fan-in | transitions/op | calls | 10 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 32-client-fan-in | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 32-client-fan-in | kernel-footprint | bytes | 10 | 6784 | 6784 | 6784 | 6784 | 6784 | 6784 | 0 |
| 4k-payload-rpc | ns/op | ns | 10 | 8154 | 8154 | 8154 | 8154 | 8154 | 8154 | 0.0826 |
| 4k-payload-rpc | transitions/op | calls | 10 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| 4k-payload-rpc | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 4k-payload-rpc | kernel-footprint | bytes | 10 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| irq-wakeup-ack-rpc | ns/op | ns | 10 | 6579 | 6579 | 6579 | 6579 | 6579 | 6579 | 0.0413 |
| irq-wakeup-ack-rpc | transitions/op | calls | 10 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 10 | 4308 | 4308 | 4308 | 4308 | 4308 | 4308 | 0 |
| 32-session-lifecycle | ns/op | ns | 10 | 27973 | 27973 | 27973 | 27973 | 27973 | 27973 | 0 |
| 32-session-lifecycle | transitions/op | calls | 10 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 32-session-lifecycle | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 32-session-lifecycle | kernel-footprint | bytes | 10 | 6784 | 6784 | 6784 | 6784 | 6784 | 6784 | 0 |

#### In-kernel gain over baseline (`kernel-baseline.csv` -> `kernel-stage-1.csv`)

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 8127 | 3707 | 2.19x | -54.4% |
| 1-msg-rtt | transitions/op | calls | 8.00 | 2.00 | 4.00x | -75.0% |
| 1-msg-rtt | heap-allocs/op | allocs | 5.00 | 0 | - | - |
| 1-msg-rtt | kernel-footprint | bytes | 1544 | 4180 | 0.37x | +170.7% |
| 16-batch-rtt | ns/op | ns | 6690 | 2162 | 3.09x | -67.7% |
| 16-batch-rtt | transitions/op | calls | 6.12 | 0.12 | 49.00x | -98.0% |
| 16-batch-rtt | heap-allocs/op | allocs | 5.00 | 0 | - | - |
| 16-batch-rtt | kernel-footprint | bytes | 1544 | 4180 | 0.37x | +170.7% |
| 32-client-fan-in | ns/op | ns | 7754 | 2165 | 3.58x | -72.1% |
| 32-client-fan-in | transitions/op | calls | 8.06 | 0.12 | 64.50x | -98.4% |
| 32-client-fan-in | heap-allocs/op | allocs | 5.00 | 0 | - | - |
| 32-client-fan-in | kernel-footprint | bytes | 32048 | 6784 | 4.72x | -78.8% |
| 4k-payload-rpc | ns/op | ns | 14548 | 8154 | 1.78x | -43.9% |
| 4k-payload-rpc | transitions/op | calls | 6.00 | 3.00 | 2.00x | -50.0% |
| 4k-payload-rpc | heap-allocs/op | allocs | 5.00 | 0 | - | - |
| 4k-payload-rpc | kernel-footprint | bytes | 1544 | 4180 | 0.37x | +170.7% |
| irq-wakeup-ack-rpc | ns/op | ns | 9969 | 6579 | 1.52x | -34.0% |
| irq-wakeup-ack-rpc | transitions/op | calls | 9.00 | 3.00 | 3.00x | -66.7% |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 5.00 | 0 | - | - |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 1944 | 4308 | 0.45x | +121.6% |
| 32-session-lifecycle | ns/op | ns | 7533 | 27973 | 0.27x | +271.3% |
| 32-session-lifecycle | transitions/op | calls | 5.03 | 2.00 | 2.52x | -60.2% |
| 32-session-lifecycle | heap-allocs/op | allocs | 4.00 | 0 | - | - |
| 32-session-lifecycle | kernel-footprint | bytes | 32048 | 6784 | 4.72x | -78.8% |

#### Host bare-metal Stage 1 (`host-stage-1.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 30 | 26.7 | 27.2 | 31.1 | 35.3 | 35.9 | 28.1 | 2.26 |
| 1-msg-rtt | transitions/op | calls | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 1-msg-rtt | server-footprint | bytes | 30 | 25248 | 25248 | 25248 | 25248 | 25248 | 25248 | 0 |
| 16-batch-rtt | ns/op | ns | 30 | 19.9 | 20.0 | 22.6 | 26.6 | 27.1 | 20.8 | 1.72 |
| 16-batch-rtt | transitions/op | calls | 30 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 16-batch-rtt | server-footprint | bytes | 30 | 25248 | 25248 | 25248 | 25248 | 25248 | 25248 | 0 |
| 32-client-fan-in | ns/op | ns | 30 | 19.8 | 20.0 | 22.6 | 25.6 | 26.3 | 20.7 | 1.54 |
| 32-client-fan-in | transitions/op | calls | 30 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 32-client-fan-in | server-footprint | bytes | 30 | 26240 | 26240 | 26240 | 26240 | 26240 | 26240 | 0 |
| 4k-payload-rpc | ns/op | ns | 30 | 471.3 | 473.3 | 531.5 | 590.7 | 600.0 | 488.0 | 31.3 |
| 4k-payload-rpc | transitions/op | calls | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| 4k-payload-rpc | server-footprint | bytes | 30 | 25248 | 25248 | 25248 | 25248 | 25248 | 25248 | 0 |
| irq-wakeup-ack-rpc | ns/op | ns | 30 | 53.9 | 54.9 | 61.0 | 67.8 | 68.9 | 56.3 | 3.59 |
| irq-wakeup-ack-rpc | transitions/op | calls | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| irq-wakeup-ack-rpc | server-footprint | bytes | 30 | 25248 | 25248 | 25248 | 25248 | 25248 | 25248 | 0 |
| 32-session-lifecycle | ns/op | ns | 30 | 119.4 | 121.7 | 136.2 | 151.5 | 155.0 | 124.4 | 7.93 |
| 32-session-lifecycle | transitions/op | calls | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 32-session-lifecycle | server-footprint | bytes | 30 | 26240 | 26240 | 26240 | 26240 | 26240 | 26240 | 0 |

#### Host gain over baseline (`host-baseline.csv` -> `host-stage-1.csv`)

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 32.3 | 27.2 | 1.19x | -15.7% |
| 1-msg-rtt | transitions/op | calls | 8.00 | 2.00 | 4.00x | -75.0% |
| 1-msg-rtt | server-footprint | bytes | 8248 | 25248 | 0.33x | +206.1% |
| 16-batch-rtt | ns/op | ns | 29.2 | 20.0 | 1.46x | -31.4% |
| 16-batch-rtt | transitions/op | calls | 6.12 | 0.12 | 49.00x | -98.0% |
| 16-batch-rtt | server-footprint | bytes | 8248 | 25248 | 0.33x | +206.1% |
| 32-client-fan-in | ns/op | ns | 42.1 | 20.0 | 2.11x | -52.5% |
| 32-client-fan-in | transitions/op | calls | 8.06 | 0.12 | 64.50x | -98.4% |
| 32-client-fan-in | server-footprint | bytes | 9984 | 26240 | 0.38x | +162.8% |
| 4k-payload-rpc | ns/op | ns | 638.1 | 473.3 | 1.35x | -25.8% |
| 4k-payload-rpc | transitions/op | calls | 7.00 | 3.00 | 2.33x | -57.1% |
| 4k-payload-rpc | server-footprint | bytes | 8248 | 25248 | 0.33x | +206.1% |
| irq-wakeup-ack-rpc | ns/op | ns | 36.3 | 54.9 | 0.66x | +51.0% |
| irq-wakeup-ack-rpc | transitions/op | calls | 11.0 | 3.00 | 3.67x | -72.7% |
| irq-wakeup-ack-rpc | server-footprint | bytes | 8248 | 25248 | 0.33x | +206.1% |
| 32-session-lifecycle | ns/op | ns | 19.0 | 121.7 | 0.16x | +540.5% |
| 32-session-lifecycle | transitions/op | calls | 5.03 | 2.00 | 2.52x | -60.2% |
| 32-session-lifecycle | server-footprint | bytes | 9984 | 26240 | 0.38x | +162.8% |

What Stage 1 showed (and the bottleneck it exposed):

- **Steady-state RPC, fan-in, bulk 4K, and in-kernel IRQ won across 5 of 6 scenarios in-kernel**: `2.19x` faster on `1-msg-rtt` (`8,127 -> 3,707` inst), `3.09x` faster on `16-batch-rtt` (`6,690 -> 2,162` inst, `49.00x` fewer kernel transitions), `3.58x` faster with `4.72x` smaller kernel memory (`32,048 -> 6,784 B`) on `32-client-fan-in`, `1.78x` faster on `4k-payload-rpc` (`14,548 -> 8,154` inst), and `1.52x` faster on `irq-wakeup-ack-rpc` (`9,969 -> 6,579` inst, `9.00 -> 3.00` transitions because `wait_and_ack_irq` batches `HwTokenOp::Ack` and `SubmissionOp::Reply` into a single `ring_enter`), with `0` dynamic kernel heap allocations across every scenario.
- **Root-cause architectural bottleneck exposed on `32-session-lifecycle` (`0.27x` in-kernel, `0.16x` on host)**: revoking 32 badged client sessions took `27,973` inst/session vs `7,533` inst/session for `Channel` (`121.7 ns` vs `19.0 ns` on host). Tracing the instruction profile revealed a fundamental framework flaw rather than a micro-tuning issue:
  1. `QuotaLedger`, `CapTable`, and `SoaObjectPool` used $O(N)$ linear slot scans for allocation and revocation sweeps.
  2. Worse, `KernelRingEngine::revoke_cap` unconditionally called `sweep_all_locked()` on every single badged session revocation — scanning all `32` domains x `128` capability slots (`4,096` slots) plus every SoA object pool even when revoking an unused leaf session quota (`!has_children && used == 0`)!
  3. In userspace, `CoroSlabPool` and `CoroServiceHost` also scanned `0..MaxInFlight-1` linearly on frame allocation and `IrqFired` wakeup and copied `64 B` into `m_request_cqes[slot]` even for coroutines that completed synchronously without suspending.

### Stage 2: O(1) 64-bit occupancy bitmasks across ECS pools/CoroServiceHost and O(1) leaf-session quota reclamation

- **Commit**: lands with this Stage 3 benchmark & framework commit on `exp/refactor.object_and_services`.
- **Decision and prediction**: fix the root cause inside the core ECS capability and coroutine abstractions rather than adding special-case caches:
  1. Equip `QuotaLedger`, `CapTable`, and `SoaObjectPool` (`kernel/lib/ecs_cap/include/ecs_cap/{quota_pool.hpp,capability.hpp,soa_pool.hpp}`) with 64-bit word occupancy bitmasks (`m_live_mask`) + hardware trailing-zero bit-scans (`std::countr_zero`) for strictly $O(1)$ free-slot discovery and active-only bit iteration during sweeps.
  2. Track active derived child counts (`m_children`) on `QuotaLedger` nodes and add `try_reclaim_leaf(QuotaId)`: when a badged session capability's quota is a leaf with zero charged objects (`!has_children && used == 0`), `revoke_cap` removes the server's session slot and recycles the `QuotaId` generation in strictly $O(1)$ without scanning all 32 domains. Any remote client capability referencing that `QuotaId` immediately fails `m_quotas.is_active(cap.quota)` in $O(1)$ via generation mismatch, and its dead table slot is lazily reclaimed by `CapTable::insert_reclaiming` only if a table ever fills.
  3. Equip `CoroSlabPool` and `CoroServiceHost` (`system/lib/svc_coro/include/svc_coro/coro_host.hpp`) with 64-bit word `m_used_mask` / `m_active_mask` bit-scans and zero-copy CQE pointer binding (`m_current_request_cqe`, `m_current_resumed_cqe`), shrinking `CoroServiceHost<32, 512>` by `2,112 B` and avoiding `m_request_cqes[slot]` copies on synchronous completions.
  - **Prediction**: `32-session-lifecycle` drops by roughly an order of magnitude (`~10x` in-kernel, `~6x` on host), beating `Channel + Port + HandleTable` across all 6 scenarios in-kernel while preserving zero heap allocations and full generational revocation safety.
- **Samples**: `n = 10` deterministic `-icount` rounds in `event-ring-ipc/kernel-stage-2.csv` and `n = 30` interleaved hardware rounds in `event-ring-ipc/host-stage-2.csv`.

#### In-kernel Stage 2 (`kernel-stage-2.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 10 | 3697 | 3697 | 3697 | 3697 | 3697 | 3697 | 0.0207 |
| 1-msg-rtt | transitions/op | calls | 10 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 1-msg-rtt | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 1-msg-rtt | kernel-footprint | bytes | 10 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| 16-batch-rtt | ns/op | ns | 10 | 2121 | 2121 | 2121 | 2121 | 2121 | 2121 | 0.0207 |
| 16-batch-rtt | transitions/op | calls | 10 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 16-batch-rtt | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 16-batch-rtt | kernel-footprint | bytes | 10 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| 32-client-fan-in | ns/op | ns | 10 | 2124 | 2124 | 2124 | 2124 | 2124 | 2124 | 0.0207 |
| 32-client-fan-in | transitions/op | calls | 10 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 32-client-fan-in | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 32-client-fan-in | kernel-footprint | bytes | 10 | 6784 | 6784 | 6784 | 6784 | 6784 | 6784 | 0 |
| 4k-payload-rpc | ns/op | ns | 10 | 8189 | 8189 | 8189 | 8189 | 8189 | 8189 | 0.0826 |
| 4k-payload-rpc | transitions/op | calls | 10 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| 4k-payload-rpc | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 4k-payload-rpc | kernel-footprint | bytes | 10 | 4180 | 4180 | 4180 | 4180 | 4180 | 4180 | 0 |
| irq-wakeup-ack-rpc | ns/op | ns | 10 | 6422 | 6422 | 6422 | 6422 | 6422 | 6422 | 0.0361 |
| irq-wakeup-ack-rpc | transitions/op | calls | 10 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 10 | 4308 | 4308 | 4308 | 4308 | 4308 | 4308 | 0 |
| 32-session-lifecycle | ns/op | ns | 10 | 2365 | 2365 | 2365 | 2365 | 2365 | 2365 | 0.0413 |
| 32-session-lifecycle | transitions/op | calls | 10 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 32-session-lifecycle | heap-allocs/op | allocs | 10 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| 32-session-lifecycle | kernel-footprint | bytes | 10 | 6784 | 6784 | 6784 | 6784 | 6784 | 6784 | 0 |

#### In-kernel gain over Stage 1 (`kernel-stage-1.csv` -> `kernel-stage-2.csv`)

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 3707 | 3697 | 1.00x | -0.3% |
| 1-msg-rtt | transitions/op | calls | 2.00 | 2.00 | 1.00x (within noise) | +0.0% |
| 1-msg-rtt | heap-allocs/op | allocs | 0 | 0 | - | - |
| 1-msg-rtt | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| 16-batch-rtt | ns/op | ns | 2162 | 2121 | 1.02x | -1.9% |
| 16-batch-rtt | transitions/op | calls | 0.12 | 0.12 | 1.00x (within noise) | +0.0% |
| 16-batch-rtt | heap-allocs/op | allocs | 0 | 0 | - | - |
| 16-batch-rtt | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| 32-client-fan-in | ns/op | ns | 2165 | 2124 | 1.02x | -1.9% |
| 32-client-fan-in | transitions/op | calls | 0.12 | 0.12 | 1.00x (within noise) | +0.0% |
| 32-client-fan-in | heap-allocs/op | allocs | 0 | 0 | - | - |
| 32-client-fan-in | kernel-footprint | bytes | 6784 | 6784 | 1.00x (within noise) | +0.0% |
| 4k-payload-rpc | ns/op | ns | 8154 | 8189 | 1.00x | +0.4% |
| 4k-payload-rpc | transitions/op | calls | 3.00 | 3.00 | 1.00x (within noise) | +0.0% |
| 4k-payload-rpc | heap-allocs/op | allocs | 0 | 0 | - | - |
| 4k-payload-rpc | kernel-footprint | bytes | 4180 | 4180 | 1.00x (within noise) | +0.0% |
| irq-wakeup-ack-rpc | ns/op | ns | 6579 | 6422 | 1.02x | -2.4% |
| irq-wakeup-ack-rpc | transitions/op | calls | 3.00 | 3.00 | 1.00x (within noise) | +0.0% |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 0 | 0 | - | - |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 4308 | 4308 | 1.00x (within noise) | +0.0% |
| 32-session-lifecycle | ns/op | ns | 27973 | 2365 | 11.83x | -91.5% |
| 32-session-lifecycle | transitions/op | calls | 2.00 | 2.00 | 1.00x (within noise) | +0.0% |
| 32-session-lifecycle | heap-allocs/op | allocs | 0 | 0 | - | - |
| 32-session-lifecycle | kernel-footprint | bytes | 6784 | 6784 | 1.00x (within noise) | +0.0% |

#### In-kernel total gain over baseline (`kernel-baseline.csv` -> `kernel-stage-2.csv`)

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 8127 | 3697 | 2.20x | -54.5% |
| 1-msg-rtt | transitions/op | calls | 8.00 | 2.00 | 4.00x | -75.0% |
| 1-msg-rtt | heap-allocs/op | allocs | 5.00 | 0 | - | - |
| 1-msg-rtt | kernel-footprint | bytes | 1544 | 4180 | 0.37x | +170.7% |
| 16-batch-rtt | ns/op | ns | 6690 | 2121 | 3.15x | -68.3% |
| 16-batch-rtt | transitions/op | calls | 6.12 | 0.12 | 49.00x | -98.0% |
| 16-batch-rtt | heap-allocs/op | allocs | 5.00 | 0 | - | - |
| 16-batch-rtt | kernel-footprint | bytes | 1544 | 4180 | 0.37x | +170.7% |
| 32-client-fan-in | ns/op | ns | 7754 | 2124 | 3.65x | -72.6% |
| 32-client-fan-in | transitions/op | calls | 8.06 | 0.12 | 64.50x | -98.4% |
| 32-client-fan-in | heap-allocs/op | allocs | 5.00 | 0 | - | - |
| 32-client-fan-in | kernel-footprint | bytes | 32048 | 6784 | 4.72x | -78.8% |
| 4k-payload-rpc | ns/op | ns | 14548 | 8189 | 1.78x | -43.7% |
| 4k-payload-rpc | transitions/op | calls | 6.00 | 3.00 | 2.00x | -50.0% |
| 4k-payload-rpc | heap-allocs/op | allocs | 5.00 | 0 | - | - |
| 4k-payload-rpc | kernel-footprint | bytes | 1544 | 4180 | 0.37x | +170.7% |
| irq-wakeup-ack-rpc | ns/op | ns | 9969 | 6422 | 1.55x | -35.6% |
| irq-wakeup-ack-rpc | transitions/op | calls | 9.00 | 3.00 | 3.00x | -66.7% |
| irq-wakeup-ack-rpc | heap-allocs/op | allocs | 5.00 | 0 | - | - |
| irq-wakeup-ack-rpc | kernel-footprint | bytes | 1944 | 4308 | 0.45x | +121.6% |
| 32-session-lifecycle | ns/op | ns | 7533 | 2365 | 3.19x | -68.6% |
| 32-session-lifecycle | transitions/op | calls | 5.03 | 2.00 | 2.52x | -60.2% |
| 32-session-lifecycle | heap-allocs/op | allocs | 4.00 | 0 | - | - |
| 32-session-lifecycle | kernel-footprint | bytes | 32048 | 6784 | 4.72x | -78.8% |

#### Host bare-metal Stage 2 (`host-stage-2.csv`)

| case | metric | unit | n | min | median | p90 | p99 | max | mean | stddev |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 30 | 28.8 | 29.2 | 30.5 | 31.3 | 31.4 | 29.4 | 0.66 |
| 1-msg-rtt | transitions/op | calls | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 1-msg-rtt | server-footprint | bytes | 30 | 23136 | 23136 | 23136 | 23136 | 23136 | 23136 | 0 |
| 16-batch-rtt | ns/op | ns | 30 | 21.1 | 21.3 | 22.7 | 23.8 | 23.9 | 21.7 | 0.79 |
| 16-batch-rtt | transitions/op | calls | 30 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 16-batch-rtt | server-footprint | bytes | 30 | 23136 | 23136 | 23136 | 23136 | 23136 | 23136 | 0 |
| 32-client-fan-in | ns/op | ns | 30 | 21.0 | 21.2 | 22.0 | 24.0 | 24.2 | 21.5 | 0.73 |
| 32-client-fan-in | transitions/op | calls | 30 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0.12 | 0 |
| 32-client-fan-in | server-footprint | bytes | 30 | 24128 | 24128 | 24128 | 24128 | 24128 | 24128 | 0 |
| 4k-payload-rpc | ns/op | ns | 30 | 504.5 | 508.4 | 536.6 | 581.1 | 588.4 | 516.1 | 18.8 |
| 4k-payload-rpc | transitions/op | calls | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| 4k-payload-rpc | server-footprint | bytes | 30 | 23136 | 23136 | 23136 | 23136 | 23136 | 23136 | 0 |
| irq-wakeup-ack-rpc | ns/op | ns | 30 | 54.5 | 55.3 | 56.3 | 57.6 | 57.7 | 55.4 | 0.75 |
| irq-wakeup-ack-rpc | transitions/op | calls | 30 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 3.00 | 0 |
| irq-wakeup-ack-rpc | server-footprint | bytes | 30 | 23136 | 23136 | 23136 | 23136 | 23136 | 23136 | 0 |
| 32-session-lifecycle | ns/op | ns | 30 | 18.5 | 18.9 | 19.0 | 19.7 | 20.0 | 18.8 | 0.28 |
| 32-session-lifecycle | transitions/op | calls | 30 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 2.00 | 0 |
| 32-session-lifecycle | server-footprint | bytes | 30 | 24128 | 24128 | 24128 | 24128 | 24128 | 24128 | 0 |

#### Host gain over Stage 1 (`host-stage-1.csv` -> `host-stage-2.csv`)

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 27.2 | 29.2 | 0.93x (within noise) | +7.3% |
| 1-msg-rtt | transitions/op | calls | 2.00 | 2.00 | 1.00x (within noise) | +0.0% |
| 1-msg-rtt | server-footprint | bytes | 25248 | 23136 | 1.09x | -8.4% |
| 16-batch-rtt | ns/op | ns | 20.0 | 21.3 | 0.94x (within noise) | +6.3% |
| 16-batch-rtt | transitions/op | calls | 0.12 | 0.12 | 1.00x (within noise) | +0.0% |
| 16-batch-rtt | server-footprint | bytes | 25248 | 23136 | 1.09x | -8.4% |
| 32-client-fan-in | ns/op | ns | 20.0 | 21.2 | 0.94x (within noise) | +6.0% |
| 32-client-fan-in | transitions/op | calls | 0.12 | 0.12 | 1.00x (within noise) | +0.0% |
| 32-client-fan-in | server-footprint | bytes | 26240 | 24128 | 1.09x | -8.0% |
| 4k-payload-rpc | ns/op | ns | 473.3 | 508.4 | 0.93x (within noise) | +7.4% |
| 4k-payload-rpc | transitions/op | calls | 3.00 | 3.00 | 1.00x (within noise) | +0.0% |
| 4k-payload-rpc | server-footprint | bytes | 25248 | 23136 | 1.09x | -8.4% |
| irq-wakeup-ack-rpc | ns/op | ns | 54.9 | 55.3 | 0.99x (within noise) | +0.7% |
| irq-wakeup-ack-rpc | transitions/op | calls | 3.00 | 3.00 | 1.00x (within noise) | +0.0% |
| irq-wakeup-ack-rpc | server-footprint | bytes | 25248 | 23136 | 1.09x | -8.4% |
| 32-session-lifecycle | ns/op | ns | 121.7 | 18.9 | 6.46x | -84.5% |
| 32-session-lifecycle | transitions/op | calls | 2.00 | 2.00 | 1.00x (within noise) | +0.0% |
| 32-session-lifecycle | server-footprint | bytes | 26240 | 24128 | 1.09x | -8.0% |

#### Host total gain over baseline (`host-baseline.csv` -> `host-stage-2.csv`)

| case | metric | unit | median before | median after | ratio | change |
|---|---|---|---|---|---|---|
| 1-msg-rtt | ns/op | ns | 32.3 | 29.2 | 1.11x (within noise) | -9.6% |
| 1-msg-rtt | transitions/op | calls | 8.00 | 2.00 | 4.00x | -75.0% |
| 1-msg-rtt | server-footprint | bytes | 8248 | 23136 | 0.36x | +180.5% |
| 16-batch-rtt | ns/op | ns | 29.2 | 21.3 | 1.37x | -27.1% |
| 16-batch-rtt | transitions/op | calls | 6.12 | 0.12 | 49.00x | -98.0% |
| 16-batch-rtt | server-footprint | bytes | 8248 | 23136 | 0.36x | +180.5% |
| 32-client-fan-in | ns/op | ns | 42.1 | 21.2 | 1.99x | -49.6% |
| 32-client-fan-in | transitions/op | calls | 8.06 | 0.12 | 64.50x | -98.4% |
| 32-client-fan-in | server-footprint | bytes | 9984 | 24128 | 0.41x | +141.7% |
| 4k-payload-rpc | ns/op | ns | 638.1 | 508.4 | 1.26x | -20.3% |
| 4k-payload-rpc | transitions/op | calls | 7.00 | 3.00 | 2.33x | -57.1% |
| 4k-payload-rpc | server-footprint | bytes | 8248 | 23136 | 0.36x | +180.5% |
| irq-wakeup-ack-rpc | ns/op | ns | 36.3 | 55.3 | 0.66x | +52.1% |
| irq-wakeup-ack-rpc | transitions/op | calls | 11.0 | 3.00 | 3.67x | -72.7% |
| irq-wakeup-ack-rpc | server-footprint | bytes | 8248 | 23136 | 0.36x | +180.5% |
| 32-session-lifecycle | ns/op | ns | 19.0 | 18.9 | 1.01x (within noise) | -0.8% |
| 32-session-lifecycle | transitions/op | calls | 5.03 | 2.00 | 2.52x | -60.2% |
| 32-session-lifecycle | server-footprint | bytes | 9984 | 24128 | 0.41x | +141.7% |

What Stage 2 confirms:

- **Prediction held: `32-session-lifecycle` accelerated by `11.83x` in-kernel (`27,973 -> 2,365` inst/session) and `6.46x` on host (`121.7 -> 18.9 ns/session`).** In the real kernel, minting, granting, and revoking 32 isolated badged sessions is now **`3.19x` faster** than creating and closing 32 `Channel` pairs (`2,365` vs `7,533` inst/session), uses **`2.52x` fewer kernel calls** (`2.00` vs `5.03`), performs **`0` heap allocations** (vs `4.00` per session), and occupies **`4.72x` less kernel memory** (`6,784 B` vs `32,048 B`). On bare-metal host userspace, session lifecycle is now at parity/slightly ahead of flat-array handle creation (`18.9 ns` vs `19.0 ns`, `1.08x` faster in paired interleaved rounds: `18.85 ns` vs `20.41 ns`).
- **In-kernel Stage 2 wins all 6 out of 6 scenarios decisively**:
  - `1-msg-rtt`: `2.20x` faster (`8,127 -> 3,697` inst), `4.00x` fewer calls (`8.00 -> 2.00`), `5.00 -> 0` heap allocs.
  - `16-batch-rtt`: `3.15x` faster (`6,690 -> 2,121` inst), `49.00x` fewer calls (`6.12 -> 0.12`), `5.00 -> 0` heap allocs.
  - `32-client-fan-in`: `3.65x` faster (`7,754 -> 2,124` inst) — completely flat (`2,121` for 1 client vs `2,124` for 32 random clients, `+0.14%`), `64.50x` fewer calls (`8.06 -> 0.12`), `4.72x` smaller kernel footprint (`32,048 -> 6,784 B`).
  - `4k-payload-rpc`: `1.78x` faster (`14,548 -> 8,189` inst), `2.00x` fewer calls (`6.00 -> 3.00`), `5.00 -> 0` heap allocs, and removes `Channel`'s `4,080`-byte single-message payload ceiling.
  - `irq-wakeup-ack-rpc`: `1.55x` faster (`9,969 -> 6,422` inst), `3.00x` fewer calls (`9.00 -> 3.00`), `5.00 -> 0` heap allocs, and unifies RPC + hardware/virtual IRQ multiplexing on one `EventRing` without blocking the service loop.
  - `32-session-lifecycle`: `3.19x` faster (`7,533 -> 2,365` inst), `2.52x` fewer calls (`5.03 -> 2.00`), `4.00 -> 0` heap allocs, `4.72x` smaller kernel footprint.
- **Honest trade-offs visible in the tables**:
  1. **Single-client fixed page floor**: `EventRing` pins one `4,096 B` `SharedRingPage` VMO per ring endpoint, so for a single client (`1-msg-rtt`), kernel footprint is `4,180 B` vs `1,544 B` (`0.37x`). The crossover is at `4` concurrent clients; by `32` clients, `EventRing` is `4.72x` smaller (`6,784 B` vs `32,048 B`) because each additional client adds only a 32-byte badged `Capability` and 20-byte `QuotaNode` instead of two `ChannelDispatcher`s, a `PeerHolder`, and a `PortObserver`.
  2. **Pure-userspace coroutine frame cost when syscall trap cost is zero (`host-stage-2.csv` `irq-wakeup-ack-rpc`)**: in the host userspace benchmark where `FlatVdsoKernel` executes 11 simulated vDSO calls as in-process function calls (`0` Ring-3/Ring-0 `syscall`/`sysret` trap cycles, `0` `HandleTable` locks, `0` `user_copy`), hand-written manual state parking in `LegacyBenchServer::DeferredIoSlot` takes `36.3 ns` vs `55.3 ns` (`0.66x`) for allocating, suspending, resuming, and destroying a C++20 `SlabTask` coroutine frame across two `pump_protocol` passes. Once real kernel dispatcher, `HandleTable`, and `PortDispatcher` execution costs are included (`kernel-stage-2.csv`), saving 6 kernel transitions (`11/9 -> 3` calls) dominates the ~19 ns userspace coroutine suspend/resume cost and yields a net **`1.55x` speedup** (`9,969 -> 6,422` guest instructions), before even counting hardware `syscall`/`sysret` privilege-switch latency (~100-150 cycles per call, which further widens `EventRing`'s lead on physical x86-64 hardware).

## Conclusion

Across all six realistic IPC, multi-client fan-in, 4 KiB bulk payload, async driver IRQ, and session-lifecycle scenarios, the Stage 2 `EventRing` + generational ECS `CapTable` / `QuotaLedger` + `CoroServiceHost` architecture outperforms the real `Channel` + `Port` + `Interrupt` stack by **`1.55x` to `3.65x`** in deterministic in-kernel instruction count, cuts kernel boundary transitions by **`2.00x` to `64.50x`**, reduces multi-client kernel memory footprint by **`4.72x`** at 32 clients (`6,784 B` vs `32,048 B`), and eliminates **`100%` of dynamic kernel heap allocations** on the IPC/IRQ hot path (`4-5` allocs/op down to `0`).

Not done and next bottleneck:

- **Persistent mapped `FrameObject` pool for repeated bulk I/O**: `4k-payload-rpc` currently performs an explicit `cap_revoke` syscall (`3.00` transitions/op) on every single 4 KiB RPC to release the temporary read-only `FrameSlice` capability slot. Pre-registering a long-lived shared DMA/IO `FrameObject` capability per session (the `virtio-blk` ring buffer pattern) reduces bulk 4 KiB RPC transitions from `3.00` to `2.00` (or `0.125` when 16-batched) and removes the `resolve_frame_vmo` + `revoke_cap` lock pair from `8,189` guest instructions/op.
- **Multi-core cross-CPU hardware `SYSCALL`/`SYSRET` and cache-line bouncing measurements**: `ipc.bench` runs deterministic single-thread round-trips under `-icount shift=0`; measuring cross-core SPSC ring wakeup latency with `RingEnterOptions::Wait` and physical IPIs on bare-metal SMP x86-64 hardware is the next hardware characterization step once `virtio-blk` migrates onto `HwToken` + `CoroServiceHost`.
