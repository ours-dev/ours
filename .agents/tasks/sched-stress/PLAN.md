# sched-stress: steps to build the mixed scheduler test

**Date**: 2026-12-23
**Status**: Accepted

## Request
A large integration test of task scheduling that covers most situations the scheduler is likely to meet. Exhausting every one is not asked.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| See DESIGN.md | | | | |

## Steps
Each step adds events to `SchedStress.Mixed` with their counts, and keeps the invariants of the steps before it. Each is specified by its count and verified by breaking what a check watches. One commit per step, made when asked.

1. Stealing, sleep, timeout, wake and Mutex contention, with the four invariants.
2. A controller that takes CPUs offline and brings them back. Done; its first run found the defect recorded in `docs/changes/261223/kernel-task.md`.
3. Priority changes while threads hold locks others wait for. Done; its runs found the wake and priority-change defects recorded in `docs/changes/261223/kernel-task.md`.
4. Suspend, kill, yield, and short-lived threads that exit and are joined or detached. Done. Directed yield is in the Yield action.

## Files
- `kernel/tests/sched_stress.cpp`: the test.
- `kernel/tests/scheduler_test_access.hpp`: reads a thread's weights.
- `kernel/tests/BUILD.gn`: its `kernel_test` target.

## Test plan
`./ours ktest --out out/<dir> 'ktest sel=SchedStress.*'` ends with `failed=0`; then `ktest sel=all` on the Fair and the default build.
