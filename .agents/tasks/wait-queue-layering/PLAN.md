# wait-queue-layering: 3-slice implementation plan

**Date**: 2027-01-02
**Status**: Implemented

## Request

Execute Option A from `DESIGN.md` under ticket `T-0136` in three verified incremental slices, opening a ticket and syncing a GitHub Issue first.

## Decisions

| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Ticket & GH issue | Open `T-0136` + `./ours ticket sync` first | Yes | — | Yes, 2027-01-02 |
| Slicing | Slice 1 (`park_with`/`wake_with`) -> Slice 2 (`WaiterState`) -> Slice 3 (`PiGraph`) | 3 atomic commits | — | Yes, 2027-01-02 |

## Steps

1. **Slice 1 — Deepen `OwnedWaitQueue` transaction API (`park_with` / `wake_with`):**
   - Add `ParkDecision`, `WakeBatchView`, `WakeResult`, `park_with()`, and `wake_with()` to `OwnedWaitQueue`.
   - Migrate `Mutex::take_or_park()` (absorbing `take_free_locked()` into `ClaimEmptyQueue`), `Mutex::release_slowpath()`, `RwLock::acquire_slowpath()`, and `RwLock::serve_waiters()`.
   - Remove `assign_owner_locked()`, `lock_for_park_and_assign_owner_or_backoff()`, `lock_for_park_and_assign_owner_locked()`, `park_and_assign_owner_locked()`, `cancel_park_and_assign_owner_locked()`, `lock_for_wake_operation_locked()`, and `wake_threads_locked()` from the public surface (keeping internal helpers private where still composed internally), and update the 2 tests in `pi_chain_test.cpp` that tested lock+cancel directly.
   - Verify with `./ours commit` (check, host tests, dbg/rel boots, sched/sync ktests).

2. **Slice 2 — Clean up `WaiterState` (`WaitKind`, `wake_from_*`, opaque `u8` tag):**
   - Replace `bool m_asleep` with `WaitKind` (`Idle`, `Sleeping`, `QueuedPlain`, `QueuedOwned`) while keeping `WaiterState::m_waitqueue` exact name/type for DWARF monitor/lldb.
   - Split `unsleep()` into `wake_from_sleep()` and `wake_from_queue()`.
   - Replace `task::WaitMode` in `WaiterState` / `OwnedWaitQueue` with an opaque `u8` tag (`waiter_tag()`), moving `RwLock`'s `Shared`/`Exclusive` enum inside `RwLock` (`rwlock.hpp`/`rwlock.cpp`).
   - Verify with `./ours commit`.

3. **Slice 3 — Extract `PiGraph` and decouple `WaitQueueBase` from `OwnedWaitQueue`:**
   - Introduce `ours/task/pi_graph.hpp` (`PiGraph`) owning `lock_chain()`, `unlock_chain()`, `propagate_edge_add()`, `propagate_edge_remove()`, `override_thread_base_profile()`, `disown_all_queues()`, and `try_unpark_waiter()`.
   - Remove `#include <ours/task/owned_wait_queue.hpp>`, `as_owned()`, `owner()`, and `try_unpark_thread()` from `WaitQueueBase` / `wait_queue.cpp`.
   - Route `Thread::suspend_or_kill()`, `Thread::override_base_profile()`, `Thread::Current::exit()`, and `WaitQueueBase::handle_timeout()` (via `PiGraph` or timeout hook) through `PiGraph` so dependencies flow strictly downward.
   - Update `OwnedWaitQueueTestAccess` and `DESIGN.md` / `RESULT.md`.
   - Final commit carries `Ticket: T-0136`, verified with `./ours commit --base develop`, merged via `./ours merge`, cleaned up, ticket synced, and pushed.

## Files

- `.agents/tasks/wait-queue-layering/{DESIGN,PLAN,RESULT}.md`
- `kernel/include/ours/task/wait_queue.hpp`
- `kernel/include/ours/task/owned_wait_queue.hpp`
- `kernel/include/ours/task/pi_graph.hpp` (new in Slice 3)
- `kernel/include/ours/sync/rwlock.hpp`
- `kernel/kernel/task/wait_queue.cpp`
- `kernel/kernel/task/owned_wait_queue.cpp`
- `kernel/kernel/task/thread.cpp`
- `kernel/kernel/task/BUILD.gn`
- `kernel/kernel/sync/mutex.cpp`
- `kernel/kernel/sync/rwlock.cpp`
- `kernel/tests/owned_wait_queue_test_access.hpp`
- `kernel/tests/pi_chain_test.cpp`
- `docs/api/kernel/include/ours/task/{wait_queue,owned_wait_queue}.hpp.md` (regenerated via `./ours check api`)

## Test plan

- Per slice: `./ours commit` runs `format-cpp`, `api-docs`, `comments`, `clang-tidy`, full build, 267 host tests, `dbg` + `rel` QEMU boots, `sched`/`sync`/`thread` `ktest` suites, and debugger check.
- Before landing on `develop`: `./ours commit --base develop` + `./ours merge --after`.
