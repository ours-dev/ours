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
Step 5 of `.agents/tasks/archive/2612/chain-lock-transaction/PLAN.md`.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why is the reserved token older than every drawn one, and not younger?
2. Why may two CPUs use reserved tokens at once without a cycle?
3. What would go wrong if the incoming thread did not call `restore()` when it has no transaction?

## A Guard on a chain lock is a transaction (2026-12-23)

**Files**
- `kernel/include/ours/sync/chain_spin_lock.hpp` (`ChainGuardPolicy`), `build/switch/kernel_switchset.gni`.
- `kernel/kernel/task/thread.cpp` (`sleep_etc()`'s timer handler), `wait_queue_base.cpp`, `scheduler.cpp`.
- `kernel/kernel/time/timer.cpp` and `timer.hpp` (`trylock_or_cancel()`).
- `system/lib/concurrent`: `save_and_use_reserved_token()` requires an active transaction.

**Symptom**
No failure seen. A `Guard` on a PI or queue lock held it under a token of its own with no transaction, so nothing stopped a second chain lock from being waited for under it, and a reschedule could be entered with or without one.

**Cause**
The lock policy took the lock by itself; the transaction was something a caller ran beside it.

**Change**
The policy of both `Guard` options saves the CPU state and begins a transaction before the acquire, finalizes it after, and ends it after the release. A second `Guard` under one traps. The timer handler of `sleep_etc()` is an `until_done()` attempt, and `trylock_or_cancel()` takes the deferred guard of such an attempt, which `handle_timeout()` uses too. A reschedule with no transaction traps.

```cpp
// before
auto &pi_lock = current_thread->get_pi_lock();
if (timer->trylock_or_cancel(pi_lock.lock())) { return Timer::HandlerResult::Handled; }
// after, inside an attempt
ChainGuard pi_guard{current_thread->get_pi_lock().lock(), ChainGuard::DEFER};
if (timer->trylock_or_cancel(pi_guard)) { return Transaction::Done{}; }
```

| option | why not |
|---|---|
| A `Guard` inside a transaction joins it | The joined lock can only be waited for, so its holder could not give way |
| Keep the raw `trylock_or_cancel(lock)` for the handler | It would be the one chain lock taken outside any transaction |

**Reference**
`zircon/kernel/include/kernel/thread.h`, `SingleChainLockGuard`.

**Verification**
- `ChainLockTransaction.AGuardOnAChainLockIsATransaction` failed before the change (no transaction inside the `Guard`) and passes after it.
- `./ours test`, both images: host tests 199 passed, `ktest` 180 passed, 41 skipped.
- `ktest sel=all` with 8 CPUs: 180 passed; 2 CPUs: 175; 1 CPU: 137; none failed. Boots with 1, 2 and 8 CPUs and 8 with 4 CPUs passed. The scheduling, PI and mutex tests passed 5 times in a row. No nested `Guard` trapped in any of them.
- `clang-tidy` reports nothing on the changed lines.
- Not measured: hardware, and what a transaction adds to each `Guard` on a PI lock.

**Deliberately not done**
- `ChainSpinLock::acquire()` and `try_acquire()` without a token stay for the tests; step 7 removes them with the token plumbing.
- A nested `Guard` is found only when its path runs. Reading the call sites found none.

**How it was found**
Step 6 of `.agents/tasks/archive/2612/chain-lock-transaction/PLAN.md`.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why does the policy end the transaction before it lets preemption back on?
2. Why does a `Guard` finalize its transaction, and what would a second lock then do?
3. Where is the transaction of a thread that is switched out while holding a `Guard`?

## A chain lock knows its transaction (2026-12-23)

**Files**
- `system/lib/concurrent`: `chain_lock.hpp` (`ChainLock<Transaction>`, the generator private), `chain_lock_guard.hpp`, `chain_lock_test_access.hpp` (new), tests.
- `kernel/include/ours/sync/chain_spin_lock.hpp`, `kernel/kernel/sync/chain_spin_lock.cpp`, `mutex.cpp`.
- `kernel/kernel/task/scheduler.cpp`, `owned_wait_queue.cpp`, `kernel/lib/kconcurrent`.
- `kernel/tests/`: `chain_spin_lock_test_access.hpp` (new) and the lock, PI and wait queue tests.

**Symptom**
No failure seen. A walk passed `held_token()` from lock to lock, and the locks it took were counted nowhere: a transaction could end, back off or acquire after `finalize()` with them held, and nothing said so.

**Cause**
The lock took whatever token its caller handed it, so it could not know which transaction it belonged to. Only the guards counted.

**Change**
The lock reads the active transaction: its token goes in the word and `note_acquired()`/`note_released()` follow. `acquire()`, `try_acquire()` without a transaction and every token parameter are gone. A reschedule opens its set with `restart()` for the incoming PI lock and closes it with `finalize()`; the thread switched to makes its own transaction active before it releases the previous thread's lock; a first run makes a transaction that holds the two locks handed over.

```cpp
// before
auto const token = queue_lock.held_token();
queue_lock_of_owner.acquire_in_chain(token);
// after
queue_lock_of_owner.acquire_in_chain();
```

| option | why not |
|---|---|
| Keep the token parameter and count in the walks | A lock could still be taken in no transaction, and each walk would keep the count by hand |
| A test holds its second token in a second transaction | Two transactions on one CPU is what the slot forbids |

**Reference**
`zircon/system/ulib/concurrent/include/lib/concurrent/chainlock.h`.

**Verification**
- `ChainLockTransaction.AChainLockCountsItselfInTheTransaction` failed before the change (0 locks counted) and passes after it.
- `./ours test`, both images: host tests 199 passed, `ktest` 181 passed, 41 skipped.
- `ktest sel=all` with 8 CPUs: 181 passed; 2 CPUs: 176; 1 CPU: 138; none failed. 12 boots with 4 CPUs passed. The lock, PI, mutex and wait queue tests passed 8 times in a row.
- `clang-tidy` reports nothing on the changed lines.
- Not measured: hardware, and the cost of the reads of the CPU's slot on a walk.

**Deliberately not done**
- The thread-safety capability of a transaction, and Zircon's conflict id that wakes a CPU that backed off.
- `docs/repairs/261215/kernel-sync.md` item 2, the shared token counter.

**How it was found**
Step 7 of `.agents/tasks/archive/2612/chain-lock-transaction/PLAN.md`.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why must the thread switched to make its transaction active before it releases the previous thread's lock?
2. Where do the two locks a first run releases get counted?
3. Why can a test not stand for an older holder with a transaction of its own on the same CPU?

## A stress test for priority-inheritance chains (2026-12-23)

**Files**
- `kernel/tests/pi_chain_stress_test.cpp` (new), `kernel/tests/BUILD.gn`.
- `kernel/tests/owned_wait_queue_test_access.hpp` (new, moved out of `pi_chain_test.cpp`).

**Symptom**
No failure seen. Every test of the chain walks sets up one interleaving by hand, and only `MutexStress` runs locks under load, with one mutex and so no chain.

**Cause**
Nothing exercised the interleavings nobody had thought of.

**Change**
`PiStress` runs 8 workers over 4 mutexes, 3 waiters that park with a deadline behind a worker, and a thread that replaces owners, suspends the waiters and overrides priorities, for 3 s. It fails when a thread stops moving for 10 s, when two threads are inside one mutex, or when a queue keeps an owner or a weight, or a thread inherits one, after everything has stopped.

| option | why not |
|---|---|
| Lock the chain locks directly | It would test the protocol and not the paths the kernel takes |
| Run a number of rounds instead of a time | How long a round takes differs tenfold between machines |

**Reference**
`kernel/tests/mutex_stress.cpp`.

**Verification**
- `./ours test`: host tests 204 passed, `ktest` 186 passed, 40 skipped.
- `PiStress` passed 10 times in a row with 4 CPUs, and with 1, 2 and 8. A run with 8 CPUs gave way about 100000 times on a mutex and 70000 on a park or an owner change. With 1 CPU no walk ever meets another, since a transaction runs with interrupts off.
- With a younger walk made to wait instead of backing off, 3 runs in 3 hung and ended in a lockup report.
- With the old owner's chain waited for (`Waiting::ForYounger` in `lock_for_owner_replacement()`), 3 runs in 3 passed: the test misses it. `PiPark.TheOldOwnersChainIsNeverWaitedFor` fails on it.
- `ktest sel=all` with 2 CPUs failed once in `MutexPi.TheSlowPathGivesWayToAnOlderWalk`, which runs before `PiStress`: `docs/repairs/261215/kernel-sync.md` item 4.
- Not verified: hardware, and weak memory ordering, which QEMU on x86 does not show.

**Deliberately not done**
- A model of the protocol.

**How it was found**
The user asked whether the chain locks can be tested by controlling timing.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why do the workers take the mutexes in one order?
2. Why does every thread of the test stay until the weights have been read?
3. Why does a run with 1 CPU never give way?
