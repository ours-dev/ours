# wait-queue-park: the plain queue's park belongs to WaitQueue

**Date**: 2026-12-25
**Status**: Implemented

## Request
Priority inheritance belongs to `OwnedWaitQueue`, ordinary blocking to `WaitQueue`: move `park_thread()` out of `WaitQueueBase`. Start only after `refactor/sched-core` (`.agents/tasks/sched-block-unlocked`) is merged into the baseline, since it rewrites the same functions.

Out of scope: the lock order, the kind of lock a queue has, the chain walk, `park()`, new types for an attempt's answer or a wait's limits, and the `Thread *` parameter that can only name the running thread.

Read against `refactor/sched-core` at `0ee5fcf8`, and checked again after its merge (`7224f1d2`).

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Where `park_thread()` and `ParkCheck` live | `WaitQueue`; `WaitQueueBase` | `WaitQueue` | None | `WaitQueue` (2026-12-25) |
| The edge-less `park_and_assign_owner()` overload | move into `OwnedWaitQueueTestAccess`; delete, and build the test chains with the production park | move: the tests keep checking what they check now | None | move (2026-12-25) |
| `wake_dequeued_thread()`, used by `WaitQueue` alone | move; stay | move | None | move (2026-12-25) |
| `dequeue_front_locked()`, used by `WaitQueue` alone | stay in the base; move, and befriend `WaitQueue` | stay: the move widens a class's access | None | move (2026-12-25) |
| `park_thread_common()` (never defined), `peek()` (returns null, no callers) | delete; keep | delete | None | delete (2026-12-25) |

Moving `dequeue_front_locked()` needs one friend, `Thread`, for its private `of()`. Written on the base's `dequeue_waiter_locked()` it touches no private member of `WaiterState`.

## Steps
None of these adds behavior, so none starts with a new failing test: the existing wait queue and PI chain tests specify them, and only the name of one call in them changes.

1. Move the edge-less park into `OwnedWaitQueueTestAccess::park_without_edge()`, built from `park_thread_preamble_locked()` and `park()`, and remove the overload. First, so that `park_thread()` is left with plain queues only. Commit: `refactor(sched): the edge-less park is the tests' own`.
2. Move `park_thread()` and `ParkCheck` to `WaitQueue` and drop the using-declaration. Commit: `refactor(sched): a plain wait queue owns its park`.
3. Move `wake_dequeued_thread()` and `dequeue_front_locked()` to `WaitQueue`, private. The second is written on `dequeue_waiter_locked()`, and `Thread` befriends `WaitQueue` for `of()`. Commit: `refactor(sched): a plain wait queue wakes its own`.
4. Delete `park_thread_common()` and `peek()`. Commit: `refactor(sched): drop two wait queue declarations nothing uses`.

Each step is verified with the `verify` skill.

## Files
- `kernel/include/ours/task/wait_queue_base.hpp`, `kernel/kernel/task/wait_queue_base.cpp`: lose what steps 2 to 4 move or delete.
- `kernel/include/ours/task/wait_queue.hpp`, `kernel/kernel/task/wait_queue.cpp`: gain `park_thread()`, `ParkCheck`, `wake_dequeued_thread()`, `dequeue_front_locked()`.
- `kernel/include/ours/task/thread.hpp`: befriends `WaitQueue`.
- `kernel/include/ours/task/owned_wait_queue.hpp`, `kernel/kernel/task/owned_wait_queue.cpp`: lose the overload.
- `kernel/tests/owned_wait_queue_test_access.hpp`: gains `park_without_edge()`.
- `kernel/tests/wait_queue_test.cpp` (two calls), `kernel/tests/pi_chain_test.cpp` (one): the new name.
- `docs/api/kernel/include/ours/task/{wait_queue,wait_queue_base,owned_wait_queue}.hpp.md`: follow the headers.

## Test plan
Both dev images build and boot, and the wait queue, PI chain, mutex, rwlock, event and semaphore tests pass in both configurations.

The preamble stays protected in the base, so `OwnedWaitQueue` can still compose a park that adds no edge; this removes only the ready-made one.
