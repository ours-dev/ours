# sched-discipline: Stage 1 (T-0142) delivered

**Date**: 2027-01-02

## Delivered

- `9f69509eb` — `refactor(task): add sched::Discipline, host-tested CBS math, and rename DisciplineKind`
  - Added global stateless `ours::task::sched::Discipline` (`kernel/kernel/task/sched/discipline.{hpp,cpp}`), `sched::DeadlineDiscipline` (`deadline_discipline.cpp`), and pure `constexpr` host-testable CBS lag arithmetic (`deadline_cbs.hpp`).
  - Added host unit tests in `kernel/kernel/task/tests/deadline_profile_test.cpp` covering CBS lag rollover invariance, `[-2C, C]` clamping, base-profile conservation, demotion clearing, join merge & hint finish, 128-bit split conservation (with and without upstream thread), and intermediate finish clamping.
  - Renamed enum `ours::task::Discipline` → `DisciplineKind` across kernel headers/sources/tests, regenerated `docs/api/`, and updated `tools/ours/monitor/runtime.py` + monitor DWARF tests.
- `b9dfb1041` — `refactor(task): switch PI to thread-only sched::Discipline and delete scheduler_pi.cpp` (`Ticket: T-0142`)
  - Replaced `Scheduler::Pi` (`scheduler_pi.cpp`, 537 lines deleted), 4 PI templates (10 instantiations), and all `OwnedWaitQueue` pass-through overloads with 4 non-template thread-only PI methods (`thread_base_profile_changed`, `upstream_thread_base_profile_changed`, `pi_edge_joined`, `pi_edge_split`) backed by one `Scheduler::Local::reprofile_thread()` helper dispatching through `sched::Discipline::of()`.
  - Adopted Option A (thread-only CBS PI): removed `OwnedWaitQueue::m_dynamic_deadline` (24 bytes saved per `OwnedWaitQueue`/`Mutex`/`RwLock`) and `friend class Scheduler`; moved `requeue_waiter_locked()` back to `OwnedWaitQueue`; skipped `Scheduler` calls on queue hops.
  - Reordered `OwnedWaitQueue::park_and_assign_owner_locked()` and `wake_threads_locked()` so contended `Mutex`/`RwLock` acquire and release preserve direct `Thread -> Thread` CBS budget conservation with the owner attached, and added O(1) `OwnedWaitQueue::earliest_deadline_finish()` reading `QueueKey` under the queue lock.
  - Updated `kernel/tests/deadline_pi_test.cpp`, `build/test_scopes.json`, `docs/design/261225/deadline-pi.md`, `.agents/skills/kernel-design/references/task.md` (ADR-T1), and `docs/api/`.

## Verification

- `./ours commit --base develop` on `b9dfb1041`:
  - `format-cpp`, `format-gn`, `lint-docs`, `api-docs`, `comments`: PASS
  - `clang-tidy`: PASS (25 files)
  - Tool tests (`tools/ours/tests`): 928 passed, 0 failed (2 skipped)
  - Host tests: 267 passed, 0 failed (including `//kernel/kernel/task/tests:deadline_profile` CBS lag tests)
  - Dual QEMU boots: `dbg` PASS (53 passed, 0 failed), `rel` PASS (59 passed, 0 failed, 8/8 required)
  - Kernel tests (`ktest`): 253 passed, 0 failed, 4 skipped across 62 suites (`DeadlinePi`, `DeadlinePiStress`, `DeadlineSched`, `DeadlineBalance`, `MutexPi`, `RwLockPi`, `PiChain`, `PiPropagate`, `OverrideStress`, `FairProfile`, `FairDebt`, etc.)
  - LLDB debugger check: PASS (18 commands read 4 CPUs)

## Deviations from the design

- `OwnedWaitQueue::earliest_deadline_finish()` reads `m_waiters.begin()->queue_key()` (guarded by `this->get_lock()`) instead of reading the front thread's `m_deadline.finish_time` without holding that thread's `m_pi_lock`, eliminating any cross-lock read race.
- `sched::PiUpdate` uses separate `Thread const *upstream` and `Thread *split_upstream` fields to avoid `const_cast`.
- `sched::Discipline::of()` uses an exhaustive `switch` instead of a function-local static array, avoiding runtime guard-variable initialization under `m_rqlock`.

## Found along the way

None

## Not done

- **Stage 2 (separate ticket):** Move scheduler internals (`ISchedule`, `FairScheduler`, `DeadlineScheduler`, options, `BalanceMode`, steal policy, `Scheduler::Impl`/`Local`) into `ours::task::sched`.
- **Stage 3 (separate ticket):** Retire `ISchedule`, move the converged 15 `*_thread`-consistent methods onto `sched::Discipline` taking per-CPU `RunQueues &`, delete 5 dead virtual methods and 5 dead option flags, and split per-CPU run-queue data from policy.
