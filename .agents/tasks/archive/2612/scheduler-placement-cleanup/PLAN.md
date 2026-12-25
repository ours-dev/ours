# scheduler-placement-cleanup: reduce Scheduler placement helpers

**Date**: 2026-12-25
**Status**: Implemented

## Request
Consolidate wake-up and migration paths, remove unused interfaces and name the
remaining methods by responsibility. Preserve scheduling and locking behavior.

## Decisions
None

## Steps
1. In one scheduler refactor commit, replace the duplicate placement sequences
   with distinct wake and migration helpers. First check for a single ThisCpu
   decision and absence of the unused scheduler methods and arguments; both
   checks fail on 6548fa4d. Cover mixed-affinity batch placement and verify
   both schedulers before committing.

## Files
- `kernel/include/ours/task/scheduler.hpp`: narrow and name the operations.
- `kernel/kernel/task/scheduler.cpp`: share placement and deferred notifications.
- `kernel/include/ours/task/run_queue.hpp`: update wake references.
- `kernel/include/ours/task/schedule.hpp`: update the remote queue contract.
- `kernel/tests/wake_place_test.cpp`: check each destination in a batch.
- `docs/api/kernel/include/ours/task/`: regenerate the three header documents.

## Test plan
Run WakePlace, Affinity, Placement and Steal, `./ours check`, `./ours test`
and `./ours test --out out/fair.x86`. Expect no failures and both images to boot.
