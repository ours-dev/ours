# wait-queue-layering: WaitQueueCore/OwnedWaitQueue/PiGraph layering refactor

**Date**: 2027-01-02

## Delivered

Landed on `refactor/T-0136` in three verified vertical slices:
- **Slice 1 (`632dcf269`):** Deepened `OwnedWaitQueue` with `park_with()` (`ParkDecision::{Done, ClaimOwner, Park}`) and `wake_with()` (`WakePlan`, `WakeBatchView`, in-lock `AfterWakeFn`); migrated `Mutex` and `RwLock`; removed `Mutex::take_free_locked()`, `OwnedWaitQueue::assign_owner_locked()`, and bare `ChainLockTransaction` / `queue_lock.release()` scaffolding from `kernel/sync`.
- **Slice 2 (`ed06bc9e9`):** Formalized `WaiterState::WaitKind` (`Idle`, `Sleeping`, `QueuedPlain`, `QueuedOwned`), split `unsleep()` into `wake_from_sleep()` and `wake_from_queue()`, replaced `task::WaitMode` with an opaque `u8` tag (moving `Shared`/`Exclusive` privately into `RwLock`), and preserved `WaiterState::m_waitqueue` name and offset for DWARF monitor/lldb.
- **Slice 3 (completing commit for `T-0136`):** Extracted `PiGraph` (`ours/task/pi_graph.hpp`, `kernel/kernel/task/pi_graph.cpp`) owning cross-node chain locking, edge propagation, `override_thread_base_profile()`, `disown_all_queues()`, `try_unpark_waiter()`, and `handle_timeout()`; removed `#include <ours/task/owned_wait_queue.hpp>`, `as_owned()`, `owner()`, and `try_unpark_thread()` from `WaitQueueBase` / `wait_queue.cpp`.

## Verification

- Slice 1 (`632dcf269`): `./ours commit` PASS — `format-cpp`, `lint-docs`, `api-docs`, `comments`, `tidy` (6 files); `host-tests` 267 passed; `dbg` boot PASS (53 passed, 13 skipped); `rel` boot PASS (59 passed, 8 skipped, 8/8 required); `ktest` 210 passed, 0 failed, 3 skipped (54 suites); `debugger` PASS.
- Slice 2 (`ed06bc9e9`): `./ours commit` PASS — `format-cpp`, `lint-docs`, `api-docs`, `comments`, `tidy` (7 files); `host-tests` 267 passed; `dbg`/`rel` boots PASS; `ktest` 210 passed, 0 failed, 3 skipped (54 suites); `debugger` PASS.
- Slice 3: verified with `./ours commit --base develop` (same full check + host tests + both boots + scoped `ktest` + debugger gate).

## Deviations from the design

- `WaitQueueBase::park_queued()` remains declared on `WaitQueueBase` (so `WaitQueueBase::park()` and `WaitQueueTestAccess::park_queued()` stay unchanged) while its definition lives in `pi_graph.cpp`, keeping `wait_queue.cpp` completely free of `owned_wait_queue.hpp` and `pi_graph.hpp` includes.
- `OwnedWaitQueue::lock_for_park_and_assign_owner_or_backoff()` and `cancel_park_and_assign_owner_locked()` were made private and bridged via `OwnedWaitQueueTestAccess` so the two white-box chain-locking tests in `pi_chain_test.cpp` remain active without exposing raw locking halves on `OwnedWaitQueue`'s public surface.

## Found along the way

- `Mutex::release_slowpath()`'s `record_handed_over_cpu(woken_onto)` must run while `m_waiters.get_lock()` is still held (because `~Mutex()` waits only for the queue lock to unlock before destroying `Mutex`). `OwnedWaitQueue::wake_with()` supports this directly via `AfterWakeFn`, executing right after `wake_threads_locked()` and before `queue_guard` drops.

## Not done

- `INotifyRequeueHook::on_notify` / `on_requeue` scaffolding is intentionally preserved for future futex requeue work.
