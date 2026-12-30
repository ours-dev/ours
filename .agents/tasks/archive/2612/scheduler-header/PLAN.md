# scheduler-header: move the adapters out of the public header in six steps

**Date**: 2026-12-30
**Status**: Implemented

## Request
The public scheduler header grows with accessors, queries, assertions and wrappers no outside code needs, because only the class has the access they use. `DESIGN.md` (Accepted) says which they are and where they go. The scope ends there: the scheduler's own operations stay declared in the class, there is no change to behaviour, state or locks, the data members stay, and `fair.hpp` and `fair.cpp` are not edited.

The work is on its own branch. The uncommitted change to `scheduler.hpp` and `scheduler.cpp` in the baseline checkout, which does not compile as it stands, is merged when it is committed.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Order with `feat/sched-idle-checker` | merge it first; do this first | merge it first: it is done and verified, and afterwards it would conflict with the moved code | - | merge it first, 2026-12-30 |
| Where to start | wait for the uncommitted change in the baseline checkout; own branch from the baseline commit, with `feat/sched-idle-checker` merged into it | own branch | - | own branch, 2026-12-30 |
| What leaves the header | every private function no outside code calls; adapters only | adapters only | - | adapters only, 2026-12-30 |

## Steps
Steps 2 to 5 change no behaviour, so the compiler and the existing tests specify them. Each starts by taking the declarations out of the header and seeing the callers fail to compile, regenerates the documents of the headers it touched, and lands by `./ours commit`. A moved body changes only by naming `self`, so its diff reads as a move. The count after each step is of private member functions in the public header, 46 once `feat/sched-idle-checker` is in.

1. **Branch and documents.** Done, `370335557`.
2. **Read-only helpers become plain functions.** Done, `d7d8c1696`: `is_misplaced`, `wait_until_off_cpu` and `is_movable`. 43 left.
3. **The tests reach thread state themselves.** Done, `1dc2d00bf`: `thread_of` and `state_of` deleted. 41 left.
4. **The shared adapters.** Done, `126b96374`. New `scheduler_impl.hpp` with `Scheduler::Impl`: `schedule_of`, `assert_thread_in_scheduler`, `with_thread_rq`, `reschedule_mask`, `num_kept`, `num_profile_reschedules`. `scheduler_pi.cpp` and the test access include it. A comment in `semaphore.hpp` names `reschedule_mask()`. 35 left. Commit: `refactor(sched): declare the shared scheduler helpers in a private header`.
5. **The adapters of one file.** Done, `059464019`. `struct Scheduler::Local` near the top of `scheduler.cpp`, with `schedule_unlocked`, `with_target_rq`, `for_each_waiting`, `is_current_charged`, `log_count`. A comment on a public function names `for_each_waiting()`. 30 left. Commit: `refactor(sched): keep the file's own scheduler helpers in scheduler.cpp`.
6. **Record and result.** Done. An entry in `kernel-design/references/task.md` (an accessor, query, assertion or wrapper of the scheduler goes in `Impl`, `Local` or a namespace of its `.cpp`; its own operations are declared in the class), `RESULT.md` with the counts and measurements, and this directory to the archive. Commit: `docs(tasks): result of scheduler-header`.

A first version of steps 4 and 5 moved the operations too; it landed as `661b2ac35` and `9fa8be916` and was reverted by `43af97eb4`.

## Files
- `kernel/include/ours/task/scheduler.hpp`: the adapters' declarations go; `struct Impl; struct Local;` arrive.
- `kernel/include/ours/task/thread.hpp`: the const `scheduler_state()` public; `SchedulerTestAccess` a friend.
- `kernel/include/ours/sync/semaphore.hpp`: a comment.
- `kernel/kernel/task/scheduler_impl.hpp`: new.
- `kernel/kernel/task/scheduler.cpp`: `Local` and the namespace functions.
- `kernel/kernel/task/scheduler_pi.cpp`: calls `Impl`.
- `kernel/tests/scheduler_test_access.hpp`: includes the private header.
- `docs/api/kernel/include/ours/`: regenerated.
- `.agents/skills/kernel-design/references/task.md`: the decision.

## Test plan
- Every commit: `./ours commit`. Both images boot and the scheduler's kernel suites pass.
- After step 5: `./ours test --all`, and again with `--numa 2`. The results match those taken at step 1 (T-0016 already fails on `--numa 2`).
- Measured at step 1 and after step 5:
  - `./ours perf code-size` on the rel image, the closures of `park_thread`, `unpark_thread` and `preempt` within `ours::task::`.
  - `SMP=2 ./ours perf step-count` of `Thread::Current::yield()` under `switch.bench samples=100000`.
- Expected: neither grows. A function that is now inlined, for having a body in its class, sheds a call, a return and a frame. If something grows, find the commit and explain it before going on.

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

After step 5 each code size is no larger, and each instruction group is no more than 5 above where it is here.
