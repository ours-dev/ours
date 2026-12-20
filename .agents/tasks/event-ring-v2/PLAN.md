# event-ring-v2: staged implementation and zero-regression benchmark plan

**Date**: 2026-12-20
**Status**: Accepted

## Request

Redesign the `EventRing` framework on `exp/refactor.object_and_services` from first principles (without incremental patches) so that it covers all real-world Zircon communication and event scenarios — per-process lock-free `CapSpace`, decoupled `Endpoint` (single-thread direct + multi-worker MPMC + crash rebind) and configurable-capacity `EventRing`, static event-slot reservation with lossless in-place SQ backpressure, `deadline` timeouts + unified `TimerToken`/`SignalToken`/`HwToken` `EventSource`s, `SQE_FLAG_CHAIN` multi-capability transactions, and ergonomic `RingClient` — then benchmark V2 (`Stage 3`) against V1 (`Stage 2`) and the traditional 3-component stack (including a 1-syscall `channel_call` baseline and SMP contention) across the same scenarios to verify zero performance loss.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| V2 architecture & performance verification | 1. Incremental patches on V1 `KernelRingEngine`; 2. Clean 4-primitive V2 architecture verified head-to-head against V1 (`Stage 2`) and traditional stack across all scenarios | Option 2 | Covering all traditional scenarios in one comprehensive design will likely incur a performance trade-off compared to V1 (`Stage 2`) on the existing 6 scenarios | Option 2 (2026-12-20) |

## Steps

1. **Stage 1 — First-Principles V2 Core Framework, Multi-Scenario Kernel/Userspace Runtime, and End-to-End Tests**:
   - Upgrade `//kernel/lib/ecs_cap` (`CapTable` 4x `std::atomic<u64>` torn-read-free lockless `resolve`, `PrimitiveKind::{Endpoint, TimerToken, SignalToken}`).
   - Upgrade `system/public/ours/{event_ring.hpp,syscalls/event_ring.gni}`, `//system/lib/event_ring` (`DynamicRingView`, in-place SQ cursor commit, `SQE_FLAG_CHAIN`, `EndpointOp`/`TimerOp`/`SignalOp`, and 2-line `RingClient`), and `//system/lib/svc_coro` (`TimerExpired` and `SignalObserved` coroutine awaiters).
   - Rebuild `//kernel/lib/event_ring_k` and `ProcessDispatcher` integration around embedded `DomainCapSpace`, lockless hot-path capability resolution, coalesced per-ring `cq_lock` + local `ReplySlot` bitmasks, decoupled `Endpoint` (1..8 worker rings), contiguous multi-page ring VMOs (`16..256`), static Oneshot event slot reservation + lossless `WaitSend` backpressure, `TimerToken` (`time::Timer`), `SignalToken` (`object::SignalObserver`), and `SQE_FLAG_CHAIN`.
   - Expand host tests, `kernel/tests/event_ring_test.cpp`, and `system/app/shell/shell_tests.cpp` covering every new primitive and failure/backpressure edge case; pass 4-gate `boot_check.py`.
2. **Stage 2 — Head-to-Head V2 (`Stage 3`) vs V1 (`Stage 2`) vs Traditional (+ `channel_call` & SMP) Benchmarks and `docs/perf/261220/event-ring-ipc.md`**:
   - Run the exact 6 scenarios on both `ipc.bench` (`QEMU -icount shift=0` -> `kernel-stage-3.csv`) and `event-ring-ipc-bench` (`host-stage-3.csv`), plus add `1-msg-channel-call` (Zircon-style 1-syscall fast path) and 2-CPU SMP concurrent `Endpoint` throughput/contention verification.
   - Generate all statistical and `--compare` tables (`Stage 2 -> Stage 3` and `Baseline -> Stage 3`) via `python3 scripts/perf_stats.py`, evaluate the user's prediction transparently in `docs/perf/261220/event-ring-ipc.md` and `.agents/tasks/event-ring-v2/RESULT.md`, pass `lint_docs.py` + `boot_check.py`, and commit.

## Files

- `.agents/tasks/event-ring-v2/{DESIGN.md,PLAN.md,RESULT.md}` — first-principles V2 design, plan, and verified results.
- `kernel/lib/ecs_cap/include/ecs_cap/capability.hpp` and `kernel/lib/ecs_cap/test/ecs_cap_test.cpp` — torn-read-free lockless 4-word `CapTable` and extended `PrimitiveKind` enum.
- `system/public/ours/event_ring.hpp` and `system/public/ours/syscalls/event_ring.gni` — `endpoint_create`, configurable `RingCreateOptions::Cap32..Cap256`, `RingEnterOptions::WaitSend`, `ring_enter` `Instant deadline` (+ 5-arg inline default overload), and `EVENT_SOURCE_TIMER`.
- `system/lib/event_ring/include/event_ring/{descriptor.hpp,ring_buffer.hpp,mapped_ring.hpp,router.hpp,ring_client.hpp}` and `system/lib/event_ring/test/event_ring_test.cpp` — `DynamicRingView`, in-place SQ peek/advance, `SQE_FLAG_CHAIN`, `EndpointOp`/`TimerOp`/`SignalOp`, and ergonomic `RingClient`.
- `system/lib/svc_coro/include/svc_coro/coro_host.hpp` and `system/lib/svc_coro/test/svc_coro_test.cpp` — `TimerExpired` and `SignalObserved` coroutine suspension tickets and helpers.
- `kernel/object/include/ours/object/process_dispatcher.hpp` and `kernel/object/process_dispatcher.cpp` — embedded `DomainCapSpace` pointer and deterministic `finish_dead_transition()` teardown.
- `kernel/lib/event_ring_k/include/event_ring_k/engine.hpp` and `kernel/lib/event_ring_k/src/engine.cpp` — lock-free hot-path `DomainCapSpace` resolution, coalesced `RingRuntime::cq_lock` + local `ReplySlot`s, decoupled `Endpoint` MPMC routing, contiguous multi-page ring VMOs, reserved-slot lossless backpressure, `TimerToken`, `SignalToken`, and `SQE_FLAG_CHAIN`.
- `kernel/lib/syscall/src/{event_ring.cpp,event_ring_bridge.cpp}` — `endpoint_create`, `ring_enter` `deadline`, and `cap_import` `TimerToken` / `SignalToken` support.
- `kernel/tests/event_ring_test.cpp` and `system/app/shell/shell_tests.cpp` — kernel and Ring-3 multi-process verification of all V2 primitives.
- `benches/kernel/ipc/ipc_bench.cpp`, `benches/system/lib/event_ring/event_ring_ipc_bench.cpp`, `docs/perf/261220/event-ring-ipc.md`, and `docs/perf/261220/event-ring-ipc/{kernel,host}-stage-3.csv` — Stage 3 V2 benchmarks, Zircon-style `channel_call` & SMP comparisons, and `perf_stats.py` report.

## Test plan

- `python3 scripts/lint_docs.py .agents/tasks/event-ring-v2/DESIGN.md .agents/tasks/event-ring-v2/PLAN.md` passes with zero violations.
- All host unit tests (`189` suites), in-kernel `ktest` (`148` suites including expanded `event_ring.test`), and dual-image QEMU boots (`dbg` and `rel` via `python3 .agents/skills/verify/scripts/boot_check.py --no-build`) pass with zero errors.
- `python3 scripts/perf_stats.py --compare` on `kernel-stage-2.csv` vs `kernel-stage-3.csv` and `host-stage-2.csv` vs `host-stage-3.csv` verifies whether V2 suffers any regression on the 6 core scenarios, and `python3 scripts/lint_docs.py` passes on all updated docs.
