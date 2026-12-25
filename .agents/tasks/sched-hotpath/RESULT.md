# sched-hotpath: six-stage scheduling and context-switch hot-path optimization

**Date**: 2026-12-25

## Delivered

All work landed on branch `perf/sched-hotpath` in `.worktrees/perf-sched-hotpath` (branched from `baseline/20260824` at `b1646b64`), leaving the baseline worktree untouched:

- **Baseline** (`7224f1d2`): recorded deterministic baseline samples (`baseline-insns.csv`, `baseline-switch-icount.csv`, `baseline-preemptdeadline-icount.csv`, `baseline-codesize.csv`) in `docs/perf/261225/sched-hotpath/`.
- **Stage 1** (`62b6c53f`, perf record `200a6406`): centralized real and virtual runtime slice charging in `RunQueueGuard` (`Scheduler::update_runtime()`), excluded `m_idle_thread` from `Fair` callbacks (fixing `docs/repairs/261103/kernel-task-sched.md` item 7), removed 6 duplicate `Fair::update_thread()` calls and `Fair::yield_thread()`'s self-cancelling `mark_preempt_pending()`, switched `Scheduler::yield_to_thread()` to `RunQueueGuard`, and added `Charge.IdleThreadStaysOutOfFairAccounting`.
- **Stage 2** (`22d8059d`, perf record `f972d41b`): re-anchored `PRIORITY_TO_WEIGHT_MAP` at `MID_WEIGHT == Weight{1}` (`1.0 == 65536`), added a `64`-bit `idivq` fast path to `ffl::Fixed::operator/` plus `mul_floor`/`mul_ceil` (`mul_shr_ceil`) and `div_floor`/`div_ceil` (fixing negative sub-unit `WeightedTime::from_raw(-1)` floor truncation in `weighted_mean_offset`), retired `to_virtual_time` and `to_real_time` across `kernel/` and `benches/`, and added `FairRunQueue::empty()` fast paths plus `FairRunQueue::sums()` loop hoisting in `Fair::evaluate_next_thread()` and `Fair::slice_left()`.
- **Stage 3** (`c64c1412`, perf record `9d14440e`): removed dead `Scheduler::Mode::Idle`, empty `HpTick` and `Save`/`Restore` branches, derived `is_blocking` from `Mode::Block` to eliminate `5` `ktl::read_once(m_state)` loads per reschedule, added `CpuAffinity::hard_mask()`/`hard_allows()`/`hard_intersects()` to avoid `m_soft_affinity` loads on `is_misplaced()`, templated `RunQueueGuard<Option>` to use `sync::NoIrqSave` where interrupts are already off, used `%gs` `IdleThread::Current::get()` and read-before-clear `m_next_thread`, and streamlined `Thread::Current::yield/preempt/reschedule` to one `%gs` read and `enable_preemption_delay_resched()`.
- **Stage 4** (`cf9a727f`, perf record `42cc491b`): simplified `PreemptionState::m_counter` to a single `u32` (`0 == preemptible`, retiring `NoReschedEager` and `NoReschedPreempt`), replaced `std::atomic<CpuMask> m_pendings` with `std::atomic<u64>` using `relaxed` `fetch_or`/`fetch_and` (fixing `docs/repairs/261103/kernel-task-sched.md` item 33 and remote `has_preempt_request()` visibility, covered by `Charge.RemotePreemptMarkIsVisibleToRunningThread`), inlined `m_pendings == 0` fast paths, replaced out-of-line `Cpu::id()` on scheduler/IPI hot paths with `mm::CpuLocal::current_cpu()`, guarded `Balancer::balance_if_due()` clock reads by `enabled()` and `period != 0`, and skipped `IpiService::send_resched()` on empty or local-only `reschedule_mask()` calls.
- **Stage 5** (`58602d2d`, perf record `968ed614`): retired `ustl::Ref<Schedule> m_schedule` from `SchedulerState` (`-16` B per `Thread`), exposed `Fair` as a stateless interface in `fair.hpp` with hot hooks (`put_prev_thread`, `set_next_thread`, `on_thread_unpark`, `yield_to_thread`, `evaluate_preempt`) inlined in `schedule.hpp`, replaced `ustl::Dyn` `Schedule` with closed-enum static `Schedule` dispatch (retaining `Discipline::Deadline` under compile-time rank `static_assert`s), and removed `Balancer::select_target_cpu()`'s dead indirect call (`docs/repairs/261103/kernel-task-sched.md` item 8).
- **Stage 6** (`754febc5`): retired `SchedClock` (`sched_clock.hpp`, `sched_clock.cpp`) directly into `RunQueue::m_clock`, passed `RunQueue`'s sampled `TimePoint` through `TimerQueue::set_preemption_deadline()` (under `sync::NoIrqSave`) -> `TickDevice::program_event()` -> `ClockEventDevice::arm_or_park()` / `program_event()` to eliminate the second `SteadyClock::now()` hardware read per switch (`docs/repairs/261013/kernel-time.md` item 1), guarded `VmAspace::switch_aspace()` inline on `prev_aspace != next_aspace`, and restricted user FS/GS base save/restore in `X86Thread::switch_thread()` to user threads (`m_user_thread != nullptr`) under a single `FEATURE_HAS_FSGSBASE` check.
- **Boundary cleanup** (`1b0420d7`): narrowed `RunQueue` to the 7-field, 8-method per-CPU discipline capability view (`lock`, `cpu`, `current`, `clock`, `is_current_charged`, `queue`, `mark_preempt_pending`, `nominate`), removed `24` B/CPU of dead `RunQueue` fields and `restart_current_slice()`, moved `m_prev_thread`, `m_migrating_threads`, cross-discipline atomic load counters, and `TimerQueue` preemption-deadline arming onto `Scheduler`, made `charge_current()` private to `RunQueue`, and updated `lldb_ours.py` and `build/test_scopes.json`.

## Verification

- **Static checks**: `./ours check` (`format-cpp`, `format-gn`, `lint-docs`, `comments`, and `clang-tidy`) passed cleanly after every stage.
- **Full functional & stress tests** (`./ours test --all` at Stage 6):
  - `dbg` boot + ring-3 shell/driver suite: `51 passed, 5 skipped, 0 failed, 0 error lines`.
  - `rel` boot + ring-3 shell/driver suite: `49 passed, 8 skipped, 0 failed, 8/8 required, 0 error lines`.
  - Host unit tests: `209 passed, 0 failed` (including new `ffl::Fixed` `static_assert` checks in `fixed_test.cpp`).
  - Kernel test suites (`ktest --all`): `278 passed, 0 failed, 18 skipped` (including `Charge.*`, `Fair*`, `Pi*`, `MutexPi.*`, `MutexStress.*`, `SchedStress.*`, `Affinity.*`, `Hotplug.*`, `Placement.*`, `Steal.*`, `YieldTo.*`, `Timer.*`).
  - LLDB debugger smoke check: `10 commands read 4 CPUs` (`PASS`).
- **End-to-end measurements** (`docs/perf/261225/sched-hotpath.md`, `b1646b64` -> `754febc5`):
  - `Thread::Current::yield()` guest instruction count (`SMP=2 ./ours perf step-count`, `n = 30`): median **`2920 -> 1690` (`1.73x`, `-42.2%`)**, min **`2561 -> 1664` (`1.54x`, `-35.0%`)**, p90/max **`3003 -> 1865` (`1.61x`, `-37.9%`)**.
  - `switch.bench` under QEMU `-icount` (`n = 50`): median **`8657 -> 3483` ns (`2.49x`, `-59.8%`)**, `stddev` **`2867 -> 25.6` ns**.
  - `preemptdeadline.bench` block+wake `hand-off` under QEMU `-icount` (`n = 10` x `400` switches): **`6104 -> 4776` ns/switch (`1.28x`, `-21.8%`, `-1328` ns/switch)**.
  - Static call-closure & indirect calls (`dbg.0`): `ours::task::` indirect calls dropped to **`0` on `yield` (from `18`), `0` on `park` (from `12`), `0` on `unpark` (from `5`), and `2` on `preempt` (from `18`)**; `0` hot-path `__divti3` calls; `-16` B per `Thread`.
  - Bare-metal hardware PMU cycle/cache counts: not measured (run under QEMU TCG/`-icount` and LLDB single-stepping).

## Deviations from the design

1. **Decision D2 (Stage 2)**: during Stage 2 review, the user asked to retire the `to_virtual_time` / `to_real_time` wrapper functions rather than keeping bespoke conversion helpers in `scheduler_common.hpp`. We re-anchored `PRIORITY_TO_WEIGHT_MAP` at `MID_WEIGHT == Weight{1}`, enriched `ffl::Fixed` with a `64`-bit `operator/` fast path plus `mul_floor`/`mul_ceil` and `div_floor`/`div_ceil`, and replaced `to_virtual_time`/`to_real_time` directly with `real / weight` and `virt.mul_ceil(weight)`.
2. **Stage 6 `SchedClock` retirement and single-register `TimePoint` sentinel**: during Stage 6 review, the user asked whether `SchedClock` should be removed altogether. Because its historical responsibilities (direct timer hardware writes and the `SkipClock` state machine) had already moved out, we retired `sched_clock.hpp`/`.cpp` into `RunQueue::m_clock`, and passed `reading` through `TimerQueue` -> `TickDevice` -> `ClockEventDevice` as a single-register `TimePoint<>` (`TimePoint<>::min()` sentinel) rather than a two-register `16`-byte `ustl::Option<TimePoint<>>`.

## Found along the way

- **Fixed in Stage 1 (`62b6c53f`)**: `docs/repairs/261103/kernel-task-sched.md` item 7 — acquiring an idle CPU's `RunQueueGuard` previously charged `m_idle_thread` through `Fair::update_thread()` with a zero deadline and set `m_idle_thread`'s preempt-pending bit on every lock hold.
- **Fixed in Stage 2 (`22d8059d`)**: `docs/repairs/261103/kernel-task-sched.md` item 14 / negative sub-unit quotient rounding — `weighted_mean_offset(WeightedTime::from_raw(-1), Weight{1})` previously truncated toward `0` instead of flooring to `-1` ns, violating `sum >= weighted_offset(mean, weight_sum)` by `1` ulp (`2^-16` ns); resolved via `ffl::Fixed::div_floor()`.
- **Fixed in Stage 4 (`cf9a727f`)**: `docs/repairs/261103/kernel-task-sched.md` item 33 — non-atomic read-modify-write on `PreemptionState::m_pendings` and invisible remote `mark_preempt_pending()` on `has_preempt_request()` (because `NoReschedPreempt` checked the caller's CPU rather than the target thread's CPU).
- **Fixed in Stage 5 (`58602d2d`)**: `docs/repairs/261103/kernel-task-sched.md` item 8 — dead mismatched-signature `select_target_cpu` / `migrate_thread` / `on_thread_tick` / `override_thread_base_profile` hooks on `Fair` and `Schedule`.
- **Fixed in Stage 6 (`754febc5`)**: `docs/repairs/261013/kernel-time.md` item 1 (second half) — duplicate `SteadyClock::now()` read inside `ClockEventDevice::program_event()` when setting the scheduler's preemption deadline.

## Not done

- Coalescing/skipping hardware timer writes when a new preemption deadline lies within a slack window of `m_armed_deadline` (`docs/repairs/261013/kernel-time.md` item 1 remaining candidate): changes slice-expiry timing policy and requires bare-metal APIC / `IA32_TSC_DEADLINE` benchmarking before deciding.
