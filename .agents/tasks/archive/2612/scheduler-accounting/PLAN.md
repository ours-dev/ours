# scheduler-accounting: one source for locked totals and unlocked hints

**Date**: 2026-12-25
**Status**: Implemented

## Request
Fix cross-CPU observations in the isolated scheduler-family worktree. Class cleanup is separate.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Scope | Accounting alone or combined cleanup | Accounting alone | None | Accounting alone, 2026-12-25 |

## Steps
1. Require both observations to be lock-free atomics, check the existing storage fails, then
   centralize the reads and locked writes in `RunQueue`. Verify the accounting change as one unit.

## Files
- `kernel/include/ours/task/run_queue.hpp`: storage, observations and locked mutations.
- `kernel/include/ours/task/scheduler.hpp`: public observation contract.
- `kernel/kernel/task/scheduler.cpp`: selection and successful accounting updates.
- `kernel/tests/scheduler_test_access.hpp`: independent locked membership check.
- `kernel/tests/balancer_test.cpp`: remote count and weight checks.
- `docs/api/kernel/include/ours/task/scheduler.hpp.md`: generated query documentation.
- `docs/api/kernel/tests/scheduler_test_access.hpp.md`: generated test helper documentation.

## Test plan
Build the lock-free assertions first. Run the focused balancer tests and the repository checks,
host tests, debug and release boots and kernel tests for round-robin and Fair.
