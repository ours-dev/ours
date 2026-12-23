# kernel-sync changes

## A chain lock transaction crosses a context switch (2026-12-23)

**Files**
- `system/lib/concurrent`: `chain_lock.hpp` (`sync_token()`), `chain_lock_transaction.hpp` (`save_and_use_reserved_token()`, `restore()`), tests.
- `kernel/kernel/task/scheduler.cpp`, `wait_queue_base.cpp`, `owned_wait_queue.cpp`.
- `kernel/kernel/sync/mutex.cpp`, `event.cpp`, `semaphore.cpp`, `rwlock.cpp`, `chain_spin_lock.cpp`.

**Symptom**
No failure seen. A park could not run as a transaction: the CPU's slot would still name it when the next thread ran, and a second transaction on that CPU traps. So the parking sites kept hand loops or nested `Guard`s, which wait for their second lock without giving way.

**Cause**
The library had no way to set a transaction aside for another thread's and take it back.

**Change**
A reschedule in a transaction moves it, and the parking thread's PI lock, to the CPU's reserved token, which every drawn token gives way to; after the switch, on the thread switched to, its own transaction and token come back. The parking sites are `until_done()` attempts that take every lock after the first with back-off, call `finalize()`, and park.

```cpp
// before
Guard<sync::ChainSpinLock, IrqSaveAndPreemptDisable> guard{thread->get_pi_lock()};
Guard<sync::ChainSpinLock, IrqSave> queue_guard{m_wq.get_lock()};   // waits, whoever holds it
// after, inside an attempt
ChainGuard const pi_guard{thread->get_pi_lock().lock()};
ChainGuard queue_guard{m_wq.get_lock().lock(), ChainGuard::DEFER};
if (!queue_guard.acquire_or_backoff()) {
    return Transaction::Action::Backoff;
}
```

- `WaitQueueBase::park_thread()` now takes the thread's PI lock itself; only tests called it.
- `RwLock`'s two slow paths hold the queue locks they read through the attempt, in place of taking each with a `Guard` of its own.
- `Mutex::take_or_park()` no longer takes a token from its caller. Going back to spinning ends the transaction.

| option | why not |
|---|---|
| Leave the PI lock under the thread's own token across the switch | A younger walk would spin for the length of the switch |
| Count the incoming thread's lock in the transaction, with `restart()`, as `DESIGN.md` has it | The lock is taken and released by the scheduler by hand, as walk locks are; no count reads it until the lock takes its token from the transaction |

**Reference**
`zircon/kernel/kernel/scheduler.cc`, `ChainLockTransaction::Yield` and the handoff in `FinishContextSwitch()`.

**Verification**
- `ChainLockTransaction.AParkTakesItsTransactionOffTheCpuAndBringsItBack` and `AWalkBacksOffFromAThreadThatIsSwitchingOut` failed before the change (the first found the parker's transaction still on the CPU; the second panicked on `held_token() == token`) and pass after it. Two host tests cover the library's additions.
- `./ours test`, both images: host tests 199 passed, `ktest` 179 passed, 41 skipped.
- `ktest sel=all` with 8 CPUs: 179 passed; 2 CPUs: 174; 1 CPU: 136; none failed. Boots with 1, 2 and 8 CPUs and 12 with 4 CPUs passed. The scheduling, PI and mutex tests passed 5 times in a row.
- `clang-tidy` reports nothing on the changed lines.
- Not measured: hardware, and the cost of the extra save and restore on a switch.

**Deliberately not done**
- A reschedule with no transaction (a preemption, a sleep, a `Guard` holder's park) is left as it was, except that a thread it switches to may hold its PI lock under the reserved token of a transaction that switched away. Walks back off from it until it lets go.
- A first run leaves the CPU's slot empty instead of running under a bare transaction.
- The queue locks a parking callee releases are taken by hand, not by a guard.

**How it was found**
Step 5 of `.agents/tasks/chain-lock-transaction/PLAN.md`.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why is the reserved token older than every drawn one, and not younger?
2. Why may two CPUs use reserved tokens at once without a cycle?
3. What would go wrong if the incoming thread did not call `restore()` when it has no transaction?
