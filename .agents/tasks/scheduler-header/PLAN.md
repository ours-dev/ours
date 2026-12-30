# scheduler-header: move the helpers out of the public header in eight commits

**Date**: 2026-12-30
**Status**: Accepted

## Request
The public scheduler header grows with helpers no outside code needs, because only the class has the access they use. `DESIGN.md` (Accepted) says where they go. The scope ends there: no change to behaviour, state or locks, the data members stay, and `fair.hpp` and `fair.cpp` are not edited.

The work is on its own branch. The uncommitted change to `scheduler.hpp` and `scheduler.cpp` in the baseline checkout, which does not compile as it stands, is merged when it is committed.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Order with `feat/sched-idle-checker` | merge it first; do this first | merge it first: it is done and verified, and afterwards it would conflict with the moved code | - | merge it first, 2026-12-30 |
| Where to start | wait for the uncommitted change in the baseline checkout; own branch from the baseline commit, with `feat/sched-idle-checker` merged into it | own branch | - | own branch, 2026-12-30 |

## Steps
Steps 2 to 7 change no behaviour, so the compiler and the existing tests specify them. Each starts by taking the declarations out of the header and seeing the callers fail to compile, regenerates the documents of the headers it touched, and lands by `./ours commit`. A moved body changes only by naming `self`, so its diff reads as a move. The count after each step is of private member functions in the public header, 46 once `feat/sched-idle-checker` is in.

1. **Branch and documents.** `./ours worktree refactor/scheduler-header` from the baseline, merge `feat/sched-idle-checker` into it, and move this directory there. Take the measurements of the Test plan and record them here, before any code changes. No test. Commit: `docs(tasks): design and plan for scheduler-header`.
2. **Read-only helpers become plain functions.** `Thread::scheduler_state() const` becomes public; `is_misplaced`, `wait_until_off_cpu` and `is_movable` move to the anonymous namespace of `scheduler.cpp` and take `Thread const &`. Why first: it is the smallest, and it proves the access rule before anything rests on it. Check first: with the functions moved and the overload still private, the build fails with `'scheduler_state' is a private member`. 43 left. Commit: `refactor(sched): let code read a thread's scheduler state`.
3. **The tests reach thread state themselves.** `Thread` names `SchedulerTestAccess` a friend, and the access uses `Thread::of()` and `scheduler_state()`. Delete `thread_of` and `state_of`. 41 left. Commit: `refactor(sched): drop the two helpers that lend friendship to tests`.
4. **The shared helpers.** New `scheduler_impl.hpp` with `Scheduler::Impl`: `with_thread_rq`, `assert_thread_in_scheduler`, `enqueue_thread`, `dequeue_thread`, `schedule_of`, `check_profile_preempt`, `reschedule_mask`, `num_kept`, `num_profile_reschedules`. `scheduler_pi.cpp` and the test access include it. These cross files, so `Local` cannot serve them. 32 left. Commit: `refactor(sched): declare the shared scheduler helpers in a private header`.
5. **Queue membership.** `struct Scheduler::Local` near the top of `scheduler.cpp`, with `attach_thread`, `detach_thread`, `put_prev_thread`, `set_next_thread`, `account_enqueue`, `account_dequeue`, `finish_migration`, `drain_migrations`, `log_count`. 23 left. Commit: `refactor(sched): keep the queue membership helpers in scheduler.cpp`.
6. **Placement.** Into `Local`: `select_cpu_for`, `with_target_rq`, `place_woken_thread`, `enforce_affinity`, `check_unpark_preempt`, `schedule_unlocked`. 17 left. Commit: `refactor(sched): keep the placement helpers in scheduler.cpp`.
7. **Switching.** Into `Local`: `reschedule_common`, `pick_next_thread`, `prepare_next_thread`, `arm_preemption_deadline`, `switch_context`, `complete_context_switch`, `update_clock`, `charge_current`, `is_current_charged`, `for_each_waiting`. 7 left: `preempt`, `reschedule`, `yield_thread`, `yield_to_thread`, `set_idling`, `set_state`, `update_runtime`. Commit: `refactor(sched): keep the switch helpers in scheduler.cpp`.
8. **Record and result.** An entry in `kernel-design/references/task.md` (a scheduler helper goes in `Impl`, `Local` or a namespace of its `.cpp`, never in the public header), `RESULT.md` with the counts and measurements, and this directory to the archive. Commit: `docs(tasks): result of scheduler-header`.

## Files
- `kernel/include/ours/task/scheduler.hpp`: the private declarations go; `struct Impl; struct Local;` arrive.
- `kernel/include/ours/task/thread.hpp`: the const `scheduler_state()` public; `SchedulerTestAccess` a friend.
- `kernel/kernel/task/scheduler_impl.hpp`: new.
- `kernel/kernel/task/scheduler.cpp`: `Local` and the namespace functions.
- `kernel/kernel/task/scheduler_pi.cpp`: calls `Impl`.
- `kernel/tests/scheduler_test_access.hpp`: includes the private header.
- `docs/api/kernel/include/ours/task/`: regenerated.
- `.agents/skills/kernel-design/references/task.md`: the decision.

## Test plan
- Every commit: `./ours commit`. Both images boot and the scheduler's kernel suites pass.
- After step 7: `./ours test --all`, and again with `--numa 2`. The results match those taken at step 1 (T-0016 already fails on `--numa 2`).
- Measured at step 1 and after step 7:
  - `./ours perf code-size` on the rel image, the closures of `park_thread`, `unpark_thread` and `preempt` within `ours::task::`.
  - `SMP=2 ./ours perf step-count` of `Thread::Current::yield()` under `switch.bench samples=100000`.
- Expected: neither grows. A function that is now inlined, for having internal linkage or a body in its class, sheds a call, a return and a frame. If something grows, find the commit and explain it before going on.

### Measured at step 1
On `489603ed8`, before any code change.

| What | Result |
|---|---|
| `./ours test --all` | both images boot, 244 host tests pass, kernel tests 311 passed, 0 failed, 19 skipped |
| `./ours test --numa 2 --all` | both images boot, 244 host tests pass, kernel tests 326 passed, 1 failed (T-0016), 3 skipped |
| code bytes of the `park_thread` closure | 3657 in 11 functions |
| code bytes of the single-thread `unpark_thread` closure | 1098 in 3 functions |
| code bytes of the `preempt` closure | 4268 in 14 functions |
| instructions between two `yield()`, two runs of 30 | two groups, 1725 to 1727 and 1925 to 1927; rare intervals up to 1977 |

After step 7 each code size is no larger, and each instruction group is no more than 5 above where it is here.
