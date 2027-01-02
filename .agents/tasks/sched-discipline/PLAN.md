# sched-discipline: Stage 1 implementation plan (T-0142)

**Date**: 2027-01-02
**Status**: Accepted

## Request

Implement Stage 1 of the `sched-discipline` refactor (Option A: thread-only CBS PI): introduce `ours::task::sched::Discipline`, move Deadline CBS PI rules into `sched::DeadlineDiscipline` with host-testable pure CBS math, rename enum `ours::task::Discipline` → `DisciplineKind`, remove `OwnedWaitQueue::m_dynamic_deadline` and `Scheduler::Pi` (`scheduler_pi.cpp`), and preserve direct `Thread -> Thread` CBS budget conservation on `Mutex`/`RwLock`.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Unowned-queue CBS lag | Option A (Thread-only) / Option B (keep reservoir) | Option A | — | Option A, 2027-01-02 |
| Enum rename in `fair.*` | Rename 2 lines in `fair.cpp` + 1 comment in `fair.hpp` | Rename | — | Approved, 2027-01-02 |

## Steps

1. **Slice 1 — Pure CBS host tests, `sched::Discipline`, and `DisciplineKind` enum rename.**
   - Write host tests for CBS lag conservation, clamping, demotion, intermediate finish clamping, join merge, and 128-bit split conservation in `kernel/kernel/task/tests/deadline_profile_test.cpp`.
   - Implement `kernel/kernel/task/sched/deadline_cbs.hpp`, `kernel/kernel/task/sched/discipline.hpp`, `kernel/kernel/task/sched/discipline.cpp`, and `kernel/kernel/task/sched/deadline_discipline.cpp`.
   - Rename `ours::task::Discipline` → `ours::task::DisciplineKind` across `kernel/` and `tools/ours/monitor/` (and regenerate affected `docs/api/` files).
   - Verify host tests, monitor tool tests, format, and tidy; land as the first intermediate commit (no `Ticket:` trailer yet).

2. **Slice 2 — Switch `Scheduler` & `OwnedWaitQueue` to thread-only PI, delete `scheduler_pi.cpp`.**
   - Replace `Scheduler`'s 4 PI templates + 3 overloads with 4 non-template `Thread`-only PI methods backed by one `reprofile_thread()` helper in `scheduler.cpp` dispatching through `sched::Discipline::of()`.
   - Delete `kernel/kernel/task/scheduler_pi.cpp`, `OwnedWaitQueue::m_dynamic_deadline`, and `friend class Scheduler` on `OwnedWaitQueue`.
   - Update `OwnedWaitQueue::{park_and_assign_owner_locked, wake_threads_locked, complete_propagate, override_thread_base_profile}` so direct `Thread -> Thread` propagation keeps the owner attached, `OwnedWaitQueue` re-keys waiters itself, and non-empty queue claims pass `earliest_deadline_finish()`.
   - Update `kernel/tests/deadline_pi_test.cpp` unowned-queue test case, `kernel/kernel/task/BUILD.gn`, `build/test_scopes.json`, `docs/design/261225/deadline-pi.md`, `ADR-T1`, and `docs/api/`.
   - Verify with `./ours commit --base develop` (with `Ticket: T-0142` on this final commit).

## Files

- Created: `.agents/tasks/sched-discipline/{DESIGN,PLAN,RESULT}.md`, `kernel/kernel/task/sched/{deadline_cbs.hpp,discipline.hpp,discipline.cpp,deadline_discipline.cpp}`.
- Deleted: `kernel/kernel/task/scheduler_pi.cpp`.
- Modified: `kernel/include/ours/task/{scheduler_profiles,scheduler,scheduler_state,schedule,owned_wait_queue,wait_queue,thread,deadline,fair}.hpp`, `kernel/kernel/task/{scheduler,scheduler_impl.hpp,owned_wait_queue,wait_queue,deadline,fair}.cpp`, `kernel/kernel/task/BUILD.gn`, `kernel/kernel/task/tests/{BUILD.gn,deadline_profile_test.cpp}`, `kernel/tests/{deadline_pi_test,deadline_sched_test,deadline_balance_test,scheduler_test_access.hpp}`, `tools/ours/monitor/runtime.py`, `tools/ours/tests/{test_monitor,test_monitor_consistency,test_monitor_dwarf}.py`, `build/test_scopes.json`, `docs/api/`, `docs/design/261225/deadline-pi.md`, `.agents/skills/kernel-design/references/task.md`.

## Test plan

- Host unit tests: `//kernel/kernel/task/tests:deadline_profile` (profile + CBS lag identities).
- Python tool tests: `tools/ours/tests/test_monitor*.py` (DWARF `DisciplineKind` lookup).
- Dual-image QEMU boots (`dbg` + `rel`) and scoped `ktest` suites via `./ours commit --base develop`: `DeadlinePi`, `DeadlinePiStress`, `DeadlineSched`, `DeadlineBalance`, `PiChain`, `PiPropagate`, `OverrideStress`, `MutexPi`, `RwLockPi`, `FairProfile`, `FairDebt`, plus LLDB `debugger` check.
