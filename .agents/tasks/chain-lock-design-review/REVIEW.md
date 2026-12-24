# chain-lock-design-review: review of the chain lock structure and its users

**Date**: 2026-12-24

## Scope and method

Reviewed at `5a7f0cf0`: `system/lib/concurrent`, `kernel/lib/kconcurrent`,
`sync::ChainSpinLock`, and every user of the transaction (`owned_wait_queue.cpp`,
`wait_queue_base.cpp`, `event.cpp`, `semaphore.cpp`, `mutex.cpp`, `rwlock.cpp`,
`scheduler.cpp`, `thread.cpp`, `timer.cpp`). Authorities: `kernel-design`,
`modern-cpp-development`, `docs/design/261222/chain-lock-transaction.md`, and
Zircon's `chainlock_transaction.h`, `chainlock_guard.h`, `wait.cc` and
`scheduler.cc`.

Findings are design judgements from reading the code; each cited fact was checked
by searching the tree. Nothing was run. `clang-tidy` on the wrapper and walk
sources reported two findings in the library (listed under Minor).

The library's three objects (lock, transaction, guard) hold up. The gaps are on
the using side: nothing owns "one block of a thread" or "the chain a walk has
locked", so each caller keeps those by hand.

What is coming and will press on this: futex requeue (the `on_requeue` hook in
`owned_wait_queue.hpp:57`), disown on thread exit (repair 261215 item 3), and
contention on real hardware (repair 261215 item 2).

## What is done well

- The library knows nothing of the kernel: it builds and is tested on the host
  (`chain_lock_transaction.hpp:25`).
- A token comes only from a transaction, so a lock cannot be taken unaccounted
  (`chain_lock.hpp:231`).
- A transaction that ends holding a lock traps
  (`chain_lock_transaction.hpp:221`).
- A lone `Guard` is a transaction, so single-lock sites stayed unchanged
  (`chain_spin_lock.hpp:127`).

## High severity

None.

## Medium severity

### M1. One blocking protocol is written out four times

`event.cpp:19`, `semaphore.cpp:57`, `WaitQueueBase::park_thread()` and the
owner-less `park_and_assign_owner()` (`owned_wait_queue.cpp:761`) each take the
thread's PI lock, take the queue's lock or back off, finalize, check something,
run the preamble, drop the queue's lock and run the postamble. They differ only
in the check.

`Event` and `Semaphore` therefore know the kernel's lock order. Fix: one queue
verb that owns the transaction and takes the check as a callable returning
"done, with this status" or "block". The preamble and postamble become private.
`Mutex` and `RwLock` keep their own: they assign an owner.

### M2. The chain a walk locked is released by hand

`lock_for_owner_replacement()` (`owned_wait_queue.cpp:444`) releases at eight
sites, and `cancel_park_and_assign_owner_locked()` has to mirror its stop
points. Fix: the walk returns an owning object (head and stop point) whose
destructor releases, and `OwnerReplacement` holds two of them.

Requeue locks two queues and up to three chains in one transaction, so this is
worth doing before it.

### M3. "Finalize before writing" is not checked

`finalize()` only refuses later acquisitions. `try_unpark_thread()`
(`wait_queue_base.cpp:151`, reached from a timeout and from a kill) and
`Mutex::take_free_locked()` through `assign_owner_locked()`
(`owned_wait_queue.cpp:409`) write under a transaction that is never finalized.
Both hold every lock first, so neither is a bug today.

Fix: finalize on those two paths and `DEBUG_ASSERT(is_finalized())` in the write
verbs. The stronger form is a proof value returned by `finalize()` and required
by the write verbs, at the price of threading it through their signatures.

### M4. A woken thread retakes its PI lock only for its caller to drop it

`scheduler.cpp:748` restarts the transaction and reacquires after every blocking
switch. `Event`, `Semaphore`, `Mutex` and `RwLock` read nothing under the lock
afterwards. Because the postamble then cancels its timer holding it, the timeout
handler needs `Timer::trylock_or_cancel()`. The sleep path already cancels
outside the lock (`thread.cpp:699`) and its handler still tries
(`thread.cpp:675`).

Fix: a blocking switch does not reacquire. That removes one atomic acquire per
wake, `Transaction::restart()` (one caller) and `trylock_or_cancel()`.
`do_suspend()` reads the kill signal after resuming and would take its own lock
if it needs one. Zircon reacquires (`WaitQueue::BlockEtc()`), so this departs
from it and is the user's call. M1 comes first: with the park owning its guard,
no caller's guard is left to release an untaken lock.

## Minor and style

- `using ChainGuard = kconcurrent::ChainLockGuard<ChainSpinLock>` is written
  eight times under `kernel/kernel`; one alias belongs beside `ChainSpinLock`.
  Only the kernel's transaction test uses the default lock type of
  `kconcurrent::ChainLockGuard`.
- `chain_lock.hpp:27` begins mid-sentence.
- The comment above `handle_timeout()` (`wait_queue_base.cpp:296`) says
  `Event::wait_etc()` calls `park_thread()`; it no longer does.
- `ChainSpinLock::m_holder` repeats what the token and the CPU's active
  transaction already say. It does stay right when asked from preemptible code.
- `save_and_use_reserved_token()`, `restore()`, `SavedState`, the reserved token
  range and `sync_token()` have no kernel caller. Is a use planned?
- `ChainLockToken::value()` and `is_valid()` lack `[[nodiscard]]`
  (`modernize-use-nodiscard`).

Not proposed: a conflict id so that a backed-off CPU waits for the release
(Zircon's `WaitForConflictResolution()`) and a cheaper token for lone locks.
Both need numbers from real hardware first.

## Teaching opportunities

### T1. Manual release against ownership

`owned_wait_queue.cpp:444`: each early return must undo exactly what was taken
so far. An owning object makes the compiler do that: destructors run in reverse
order on every exit path, including one added next year.

### T2. A rule as a value

`finalize()` sets a flag that only `note_acquired()` reads. If it returned a
value that the write verbs demanded, writing before finalizing would not
compile. Zircon expresses the neighbouring rule, "a transaction exists", as the
thread-safety capability `chainlock_transaction_token`.

## Suggested follow-up order

1. Naming and comments: the `ChainGuard` alias and the two stale comments.
2. M1, the single park verb.
3. M4, if the departure from Zircon is accepted.
4. M2, before requeue.
5. M3.
