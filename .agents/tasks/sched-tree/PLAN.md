# sched-tree: steps from the static switch to the tree

**Date**: 2026-12-25
**Status**: Implemented

## Request

Make the scheduler the tree of `DESIGN.md`, with virtual `IScheduleOp`, and
carry it through to a verified tree ("do it until finish"). `fair.*` and every
scheduling algorithm stay as they are. Committing is left to the user.

## Decisions

See `DESIGN.md`.

## Steps

1. Record the unchanged tree: the full test run, and the code size and
   instruction count of the scheduling operations.
2. Add `IScheduleOp` and `FairScheduler`; move the lock and the CPU's facts into
   `Scheduler`; remove `class Schedule`. One step: the interface and the move of
   the lock cannot each compile alone without a temporary bridge.
3. Format, lint, comment documents; the full test run again.
4. Measure the same operations and compare.
5. Correct the settled-decision entry in `kernel-design` (T-0004) and write
   `RESULT.md`.

## Files

- `kernel/include/ours/task/schedule_op.hpp` — new: `IScheduleOp`.
- `kernel/include/ours/task/fair_scheduler.hpp` — new: `FairScheduler`.
- `kernel/include/ours/task/run_queue.hpp` — `CpuSlot`, and `RunQueue` as Fair's view.
- `kernel/include/ours/task/schedule.hpp` — `class Schedule` removed.
- `kernel/include/ours/task/scheduler.hpp` — owns lock, `CpuSlot`, children.
- `kernel/kernel/task/scheduler.cpp`, `scheduler_pi.cpp` — dispatch through the children.
- `kernel/tests/scheduler_test_access.hpp` — follows the moved members.

## Test plan

`./ours test --all --force`: host tests, both boots and every kernel test pass,
as they did before the change.
