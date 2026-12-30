# scheduler-header: the public scheduler header declares no adapter

**Date**: 2026-12-30

## Delivered
| Commit | What |
|---|---|
| `d7d8c1696` | `Thread::scheduler_state() const` is public; three read-only helpers are plain functions of `scheduler.cpp` |
| `1dc2d00bf` | `thread_of()` and `state_of()` are gone; `Thread` names `SchedulerTestAccess` a friend |
| `126b96374` | `Scheduler::Impl`, in the new private `scheduler_impl.hpp`, holds the six adapters more than one source calls |
| `059464019` | `Scheduler::Local`, in `scheduler.cpp`, holds the five adapters only that file calls |
| this commit | the decision in `kernel-design/references/task.md`, and this record |

The public header went from 46 private functions to 30, and from 642 lines to 547. The 30 are the scheduler's own operations. No behaviour, state, lock or lock order changed, and Fair was not edited.

## Verification
On `059464019`, against `489603ed8`.

| What | Before | After |
|---|---|---|
| `./ours test --all` | 244 host tests; kernel tests 311 passed, 0 failed, 19 skipped | the same |
| `./ours test --numa 2 --all` | kernel tests 326 passed, 1 failed (T-0016), 3 skipped | the same |
| code bytes, `park_thread` closure | 3657 in 11 functions | the same |
| code bytes, `unpark_thread` closure | 1098 in 3 functions | the same |
| code bytes, `preempt` closure | 4268 in 14 functions | the same |
| instructions between two `yield()`, two runs of 30 | 1725 to 1727, and 1925 to 1927 | 1725 to 1726, and one interval of 1926 |

The first interval of each run stands outside both groups, before (1794, 1834) as after (1793, 1794).

Each step first took the declarations out of the header and saw the callers fail to compile. Moved bodies were compared with the originals and differ only in how they name the scheduler.

## Deviations from the design
- The first version of the plan moved every private function no outside code calls. Its steps 4 and 5 landed as `661b2ac35` and `9fa8be916` and were reverted by `43af97eb4` when the user drew the line at adapters. The design and plan were rewritten (`71eb9e186`).

## Found along the way
- T-0026: `FairRequest.AThreadAsksForAPeriodUnlessToldOtherwise` is flaky, with and without these changes. It failed the first try at committing `126b96374`.
- T-0016 still fails on `--numa 2`.
- A comment in `scheduler_state.hpp` named a `Scheduler::pull_queued()` that does not exist; fixed in `d7d8c1696`.

## Not done
- Not merged into the baseline. `feat/sched-idle-checker` comes in with this branch.
- The baseline checkout still holds an uncommitted change to `scheduler.hpp` and `scheduler.cpp`, which will conflict. Its helper takes `Thread &` in a namespace, which does not compile; this branch's `Thread const &` form is the one to keep.
