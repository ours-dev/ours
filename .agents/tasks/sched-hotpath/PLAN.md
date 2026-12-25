# sched-hotpath: six-stage rollout of scheduling hot-path optimizations

**Date**: 2026-12-25
**Status**: Implemented

## Request

Eliminate unnecessary code, redundant `if` checks, repeated charging/loads, `128`-bit `__divti3` divisions, indirect dispatch hops, and cross-boundary overhead on the scheduling and context-switch hot paths in an isolated worktree (`.worktrees/perf-sched-hotpath`) and branch (`perf/sched-hotpath`), leaving the original worktree and `baseline/20260824` untouched. Scope covers `Scheduler`, `Fair`, `scheduler_common.hpp`, `PreemptionState`, `Balancer`, `IpiService`, `X86Thread::switch_thread`, and `TimerQueue::set_preemption_deadline`, without altering observable EEVDF, PI, or lock-ordering semantics.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| D1. Discipline dispatch on the hot path | 5A: Closed-enum direct dispatch; 5B: Keep `ustl::Ref<Schedule>` | 5A | None | 5A (2026-12-25) |
| D2. Real/virtual time conversion & `ffl::Fixed` arithmetic | 2A: Exact rational `(real * MID) / W`; 2B: Cached reciprocal; 2C: Re-anchor `MID_WEIGHT = Weight{1}`, enrich `ffl::Fixed`, and retire `to_*_time` | 2C | None | 2C (2026-12-25) |
| D3. `TimerQueue::set_preemption_deadline()` clock pass-through + `NoIrqSave` + `SchedClock` retirement | Yes (fold `SchedClock` into `RunQueue::m_clock`); No | Yes | None | Yes + retire `SchedClock` (2026-12-25) |
| D4. `X86Thread::switch_thread()` user-only FS/GS save/restore | Yes; Conservative | Yes | None | Yes (2026-12-25) |

## Steps

1. **Stage 1 (P1) — Single-point charging & idle-thread exclusion**:
   - Why first: establishes `RunQueueGuard` (`Scheduler::update_runtime()`) as the sole owner of slice charging (`charge_current()`, `m_exec_runtime`) and excludes `m_idle_thread` from `Fair` callbacks, removing `3` of `4` `Fair::update_thread()` calls per `yield()`, the two self-cancelling `lock xchg` barriers from `Fair::yield_thread()`'s `mark_preempt_pending()`, and idle-thread bogus preempt-pending marks (repair item 7).
   - Failing test first: `Charge.IdleRunQueueLockLeavesIdlePreemptClear` in `kernel/tests/charge_test.cpp` (acquiring an idle CPU's `RunQueueGuard` today marks `m_idle_thread`'s `PreemptionState` pending on every lock hold because `m_idle_thread` enters `Fair::update_thread()` with a zero slice).
   - Verification: `./ours check`, `./ours test 'Charge.*'`, `./ours test`, and Stage 1 `step-count` / `icount` / `code-size` measurements in `docs/perf/261225/sched-hotpath.md`.
   - Commit: `perf(sched): centralize slice charging in RunQueueGuard and skip Fair for idle`.

2. **Stage 2 (P2) — `ffl::Fixed` 64-bit arithmetic, `MID_WEIGHT = Weight{1}` re-anchoring & `FairRunQueue` loop hoisting**:
   - Why second: enriches `ffl::Fixed` (`operator/` `64`-bit `idivq` fast path, `mul_floor`/`mul_ceil`, `div_floor`/`div_ceil`), re-anchors `PRIORITY_TO_WEIGHT_MAP` at `MID_WEIGHT = Weight{1}` so `to_virtual_time` and `to_real_time` disappear in favor of `real / weight` and `virt.mul_ceil(weight)`, removes all `128`-bit `__divti3` software divisions across EEVDF arithmetic, hoists `FairRunQueue::sums()` out of `evaluate_next_thread()` and `slice_left()` loops, and adds `rq.empty()` fast paths.
   - Failing test / check first: host unit tests in `system/lib/ffl/test/fixed_test.cpp` and compile-time `static_assert` in `scheduler_common.hpp` verifying negative sub-unit `div_floor` / `weighted_mean_offset` eligibility (`WeightedTime::from_raw(-1)` must floor to `-1`) plus `11`-day and inverse checks.
   - Verification: `./ours check`, `./ours test`, and Stage 2 `step-count` / `icount` / `code-size` measurements.
   - Commit: `perf(ffl,fair): anchor MID_WEIGHT at 1.0, retire to_*_time, and hoist runqueue sums`.

3. **Stage 3 (P3) — Scheduler control-flow, affinity fast path & `NoIrqSave` guards**:
   - Why third: eliminates dead `HpTick` / `Mode::Idle` / `Save` / `Restore` checks, `5` repeated `read_once(m_state)` loads, `m_soft_affinity` loads in `is_misplaced()`, redundant `IrqSave` `pushfq`/`popfq` in `RunQueueGuard` where interrupts are already disabled, `CPU_OFFSETS` lookup for local `IdleThread`, unconditional `m_next_thread` zeroing, and triple `%gs` reads + exit `flush_pending_local()` in `Thread::Current::yield/preempt/reschedule`.
   - Failing test / check first: `Affinity.*`, `Hotplug.*`, and `Charge.*` plus `code-size` check confirming `pull_queued` / `steal_work` leave `yield()`'s call closure.
   - Verification: `./ours check`, `./ours test`, and Stage 3 `step-count` / `icount` / `code-size` measurements.
   - Commit: `perf(sched): streamline reschedule control flow and avoid redundant IrqSave`.

4. **Stage 4 (P4) — Single-word `PreemptionState` & inline CPU/IPI fast paths**:
   - Why fourth: simplifies `m_counter` to `0 == preemptible`, makes `m_pendings` an atomic `u64` bitmask with `relaxed` `fetch_or`/`fetch_and` (fixing repair item 33 and remote `has_preempt_request()` visibility), inlines `m_pendings == 0` short-circuits, replaces out-of-line `Cpu::id()` on scheduler/IPI paths with `mm::CpuLocal::current_cpu()`, guards `balance_if_due()` clock reads by `period != 0`, and fast-exits `reschedule_mask()` on empty masks.
   - Failing test first: `Charge.RemotePreemptMarkIsVisibleToRunningThread` (a remote CPU calling `mark_preempt_pending()` today leaves `has_preempt_request() == false` on the target CPU's running thread because `NoReschedPreempt` checks `Cpu::id()` of the caller rather than the target).
   - Verification: `./ours check`, `./ours test`, and Stage 4 `step-count` / `icount` / `code-size` measurements.
   - Commit: `perf(sched): use single-word PreemptionState and atomic relaxed pending mask`.

5. **Stage 5 (P5, Decision D1 = 5A) — Closed-enum direct discipline dispatch**:
   - Why fifth: retires `ustl::Ref<Schedule>` from `SchedulerState` (`-16` B/thread), dispatches `Discipline::Normal` directly to `Fair` while preserving `Discipline::Deadline` in the closed enum, removes `5`–`6` indirect thunk hops per switch, and removes `Balancer::select_target_cpu()`'s dead indirect call.
   - Failing test / check first: `./ours perf code-size` indirect-call count drop on `yield`, `park`, and `unpark`, plus full scheduler/PI test suite.
   - Verification: `./ours check`, `./ours test`, and Stage 5 `step-count` / `icount` / `code-size` measurements.
   - Commit: `perf(sched): replace type-erased Schedule dispatch with closed-enum direct calls`.

6. **Stage 6 (P6, Decisions D3 = Yes, D4 = Yes) — Low-level switch & timer deadline clock pass-through**:
   - Why sixth: skips cross-TU `VmAspace::switch_aspace()` when `prev == next`, skips FS/GS MSR/`fsgsbase` operations for kernel threads (`!is_user_thread()`) while merging the duplicate `FEATURE_HAS_FSGSBASE` check, and passes `now` (`m_sched_clock`) + `NoIrqSave` through `TimerQueue::set_preemption_deadline()` -> `TickDevice` -> `ClockEventDevice` to eliminate the second hardware clock read per switch.
   - Failing test / check first: user-space boot + ring-3 tests (`./ours test --all`) and `preemptdeadline.bench` `set new` instruction-counter reduction.
   - Verification: `./ours check`, `./ours test --all` (including `sched.stress` and `mutex.stress`), and final Stage 6 `step-count` / `icount` / `code-size` report in `docs/perf/261225/sched-hotpath.md` and `.agents/tasks/sched-hotpath/RESULT.md`.
   - Commit: `perf(sched,time,x86): elide kernel-thread FS/GS switch and pass clock reading to TimerQueue`.

## Files

- `kernel/include/ours/task/run_queue.hpp` — `RunQueue::is_charged()` helper, `mm::CpuLocal::current_cpu()`, `Fair` accessors.
- `kernel/include/ours/task/schedule.hpp` — direct `Fair` dispatch declarations / pruned unused hooks (Stage 5).
- `kernel/include/ours/task/fair.hpp` — `Fair` class interface for direct dispatch, `FairRunQueue::empty()` and `sums()` helpers.
- `kernel/kernel/task/fair.cpp` — single-point `update_thread(rq, curr, elapsed)`, `sums()` hoisting, `empty()` fast paths.
- `kernel/include/ours/task/scheduler_common.hpp` — exact rational `to_virtual_time` / `to_real_time`, direct `weighted_offset`, `64`-bit `weighted_mean_offset` and `time_until_*`, new `static_assert`.
- `kernel/include/ours/task/scheduler_state.hpp` — `CpuAffinity::hard_allows()` / `hard_intersects()`, removal of `m_schedule` (`-16` B, Stage 5).
- `kernel/include/ours/task/scheduler.hpp` — `RunQueueGuard<Option>`, retire `Mode::Idle`, direct dispatch helpers.
- `kernel/kernel/task/scheduler.cpp` — `update_runtime()` single-point charge & idle exclusion, `NoIrqSave` guards, branch/load cleanup, inline `switch_aspace` equality check.
- `kernel/kernel/task/scheduler_pi.cpp` — `NoIrqSave` / direct dispatch adjustment if needed.
- `kernel/kernel/task/thread.cpp` — single `%gs` lookup and `enable_preemption_delay_resched()` in `Thread::Current::yield/preempt/reschedule`.
- `kernel/include/ours/task/preemption_state.hpp` — single-word `u32 m_counter`, `std::atomic<u64> m_pendings`, inline zero-checks.
- `kernel/kernel/task/preemption_state.cpp` — atomic `fetch_and` in `flush_pending_remote()`, `mm::CpuLocal::current_cpu()`.
- `kernel/kernel/task/balancer.cpp` — `balance_if_due()` period check before `SteadyClock::now()`, remove dead `select_target_cpu` indirect call, `mm::CpuLocal::current_cpu()`.
- `kernel/kernel/task/ipi_service.cpp` — `targets.none()`, `mm::CpuLocal::current_cpu()`.
- `kernel/arch/x86/kernel/task/thread.cpp` — user-only FS/GS save/restore and merged `FEATURE_HAS_FSGSBASE` branch.
- `kernel/kernel/task/sched_clock.cpp` — pass `to_time_point(m_sched_clock)` to `TimerQueue::set_preemption_deadline()`.
- `kernel/include/ours/time/timer_queue.hpp` & `kernel/kernel/time/timer_queue.cpp` — optional `now` parameter and `NoIrqSave` in `set_preemption_deadline()`.
- `kernel/include/ours/time/tick_device.hpp` & `kernel/kernel/time/tick_device.cpp` — forward optional `now` to `ClockEventDevice`.
- `kernel/include/ours/time/clock_event_device.hpp` & `kernel/kernel/time/clock_event_device.cpp` — reuse supplied `now` instead of re-reading `SteadyClock::now()`.
- `kernel/tests/charge_test.cpp` & `kernel/tests/scheduler_test_access.hpp` — regression tests for Stage 1 and Stage 4.
- `docs/api/...` — regenerated API docs via `./ours docs` for modified headers.
- `docs/perf/261225/sched-hotpath.md` & `docs/perf/261225/sched-hotpath/` — raw CSV samples and per-stage statistics.

## Test plan

- Host unit tests (`./ours test`) and compile-time `static_assert`s in `scheduler_common.hpp`.
- Scoped kernel tests (`Charge.*`, `Affinity.*`, `Steal.*`, `Hotplug.*`, `ThreadJoin.*`, `Timer.*`) after each stage, and full `./ours test --all` (dual-image `dbg` + `rel` boot with PS/2 user-driver check + all `ktest` suites + `sched.stress` + `mutex.stress`) before closing.
- Deterministic guest instruction count (`SMP=2 ./ours perf step-count`), instruction-counter timings (`./ours ktest --icount` on `switch.bench` and `preemptdeadline.bench all csv`), and `code-size` after every stage, summarized with `./ours perf stats --compare`.
