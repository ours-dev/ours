# kernel-sync changes

## A thread's PI lock is a ChainSpinLock, a spin lock whose word is a chain-lock token (2026-12-15)

**Files**
- `kernel/include/ours/sync/chain_spin_lock.hpp`, `kernel/kernel/sync/chain_spin_lock.cpp` — the new lock
- `kernel/include/ours/sync/spin_lock.hpp`, `kernel/kernel/sync/spin_lock.cpp` — `spinlock::priv::note_lock_taken()` and `note_lock_dropped()`, so that a lock that is not a `SpinLock` can move the per-CPU count of spin locks held
- `kernel/include/ours/task/thread.hpp` — `m_pi_lock` and `get_pi_lock()` are `lockdep::Lock<sync::ChainSpinLock>`
- `kernel/include/ours/time/timer.hpp`, `kernel/kernel/time/timer.cpp` — `Timer::trylock_or_cancel()` takes a `ChainSpinLock`
- `kernel/kernel/task/thread.cpp`, `scheduler.cpp`, `wait_queue_base.cpp`, `owned_wait_queue.cpp`, `idle_thread.cpp`, `kernel/kernel/sync/mutex.cpp`, `rwlock.cpp`, `event.cpp`, `semaphore.cpp`, and five tests under `kernel/tests/` — every `Guard<SpinLock, ...>` over a PI lock names the new type (37 sites)
- `kernel/tests/chain_spin_lock_test.cpp`, `kernel/tests/BUILD.gn` — `ChainSpinLock.AloneBehavesLikeASpinLock`, `ChainSpinLock.ExcludesAcrossCpus`
- `kernel/kernel/sync/BUILD.gn`, `build/switch/kernel_switchset.gni` — the source, and `<concurrent/chain_lock.hpp>` on the kernel's include path (`thread.hpp` reaches it)

**Symptom**
None; this is the first step of priority inheritance for `Mutex`. The inheritance graph is walked thread to owned queue to that queue's owner to the queue it waits in, and so on, taking each thread's PI lock as the walk reaches it. Two walks from different threads can meet two nodes in opposite orders, and a spin lock that offers only "wait until it is yours" deadlocks there. `scheduler_pi.cpp` and `owned_wait_queue.cpp` hold the stubs for it (`lock_pi_chain_common()` and its three siblings) and none of it could be written while the lock was a `SpinLock`.

**Cause**
The PI lock was a `SpinLock`, whose word is the number of the CPU that holds it. A chain walk needs the word to say how old the holder's claim is, so that the younger of two walks that meet can give way (`concurrent::ChainLock`, `system/lib/concurrent`). The type had to change before any of the walk could be written, and it touches every place a thread's PI lock is taken: 71 mentions of `get_pi_lock()`, 37 of them guards.

**Change**
Before, in `Thread`:

```cpp
lockdep::Lock<sync::SpinLock> m_pi_lock{...};
```

After:

```cpp
lockdep::Lock<sync::ChainSpinLock> m_pi_lock{...};
```

and the guards at the sites, `Guard<SpinLock, IrqSave>` to `Guard<sync::ChainSpinLock, IrqSave>`, with the same two options (`IrqSave` and `IrqSaveAndPreemptDisable`), which reuse the `SpinLock` policies since those are written for any lock with `acquire()` and `release()`.

`ChainSpinLock` is the lock **taken alone**, which is every use today:

- `acquire()` draws a token and waits for the holder to let go. A fresh token is younger than any holder's, so each attempt answers "back off", and for a lock taken with nothing else held that means only "wait". It waits on a load rather than on the exchange, as `SpinLock` does. `try_acquire()` looks at the word first and draws a token only for a lock that looks free.
- `release()` takes no token. A context switch hands the outgoing thread's PI lock and the incoming thread's across it, and the thread that resumes on the far side releases the one it left behind, so the token in the word is whoever drew it, and `release()` reads it back (`m_chain.release(m_chain.holder())`) instead of asking the caller for it.
- The CPU that holds the lock is kept in a word of its own (`m_holder`), because a chain lock's word says how old the claim is and not where it runs, and `assert_held()` and `is_held()` ask for the CPU, as they did. The lock is two words where it was one.
- The lock counts as a spin lock held, so the page fault path, the lockup report and `reschedule_common()`'s assertion that a lock is held read what they read before.

The chain, with tokens shared by a walk and a backing off, is not here.

**Reference**
Zircon's `Thread` is a `ChainLockable` (`zircon/kernel/include/kernel/thread.h`), and a lock taken with nothing else held is taken with `ChainLock::AcquireFirstInChain()` (`zircon/system/ulib/concurrent/include/lib/concurrent/chainlock.h`), which keeps spinning when the answer is "back off" and asserts only against a cycle. `acquire()` here does the same. `system/lib/concurrent`'s own `acquire_first_in_chain()` traps on "back off" (`detail::require(result == Result::Retry)`), so it could not be used, since a fresh token is always the younger one (`docs/repairs/261215/kernel-sync.md`, item 1). The reserved token under reschedule is `ChainLockTransaction::SaveStateAndUseReservedToken()` in `zircon/kernel/kernel/scheduler.cc`.

**Verification**
`boot_check.py --out out/pi`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 7/7 required), host tests 186 passed, ktest 110 passed, 0 failed, 17 skipped. `--out out/pi-fair --no-tests`: dbg and rel PASS. Eight further `--no-tests` boots (five of `out/pi`, three of `out/pi-fair`), all PASS. `ChainSpinLock.*`, `OverrideStress.*`, `MutexStress.*` and `WaitQueue.*` pass under `ktest sel=...` with four CPUs. clang-tidy: no finding in the two new files.

The first `boot_check` of `out/pi` failed one check in `rel`, `routing_checks: /disk file write = PeerClosed`, and the nine boots after it did not. That check is another session's (`system/service/init/test/routing_checks`, the volume manager), which committed three changes to it while this one was being built. I have not shown that it is theirs and not this lock's; it did not come back in nine boots of both images.

A yield, counted by single-stepping (`scripts/step_count.py`, the method of `docs/perf/261215/schedule-ref.md`, 100 intervals, one run each, samples in the session scratchpad and not kept): 2282 instructions before and 2325 after under round-robin, 3057 before and 3100 after under Fair, so +43 either way. That is the tokens drawn and the holder recorded by the PI locks a yield takes. What an instruction count leaves out is the cost of the shared counter a token is drawn from, on a machine with more than one CPU to share it (repair item 2).

**Deliberately not done**
- The walk itself, a token shared by a chain, and backing off. Nothing takes two PI locks yet.
- Zircon's reserved per-CPU token: while a CPU reschedules, the locks it takes (the incoming thread's) are taken under a token that is older than every other, so that a walk that meets them gives way and the reschedule never has to. It is what `Scheduler::pick_and_lock_next_thread()` needs to take part in a back-off, which it cannot do now (it holds the outgoing thread's lock while it waits for the incoming one's). It needs a reserved range at the bottom of the token generator, which `concurrent::ChainLockTokenGenerator` has not got; it belongs with the walk.
- lockdep for a walk: the Guard records one lock per class, and the walk holds several of one class (`ThreadPiLock`). The lone sites need nothing more.
- The cost of the token counter (`docs/repairs/261215/kernel-sync.md`).

**How it was found**
The user's decision to follow Zircon with `ChainLock` (2026-12-15), after the comparison of `OwnedWaitQueue::park_and_assign_owner()` with `BlockAndAssignOwner()` showed that the walk it leaves out needs this lock.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why does a lock taken alone never need to back off, although the token it draws is younger than the holder's?
- Why does `release()` take no token, and what would break if it did?
- What does `m_holder` say that the chain lock's word does not, and who asks for it?

## A wait queue's lock is a ChainSpinLock too (2026-12-15)

**Files**
- `kernel/include/ours/task/wait_queue_base.hpp` — `m_lock` and `get_lock()` are `lockdep::Lock<sync::ChainSpinLock>`
- `kernel/kernel/sync/mutex.cpp`, `event.cpp`, `rwlock.cpp`, `semaphore.cpp`, `kernel/kernel/task/wait_queue.cpp`, `wait_queue_base.cpp`, `owned_wait_queue.cpp`, `kernel/tests/wait_queue_test.cpp` — the 22 guards of a queue's lock name the new type (`rwlock.cpp`'s `m_slow_lock` is a different lock and stays a `SpinLock`)

**Symptom**
None; the second step of priority inheritance for `Mutex`. A walk along the inheritance chain locks thread, queue, owner thread, queue, and so on, so it takes queue locks in the middle of a run of thread locks.

**Cause**
A lock that cannot answer "back off" deadlocks a walk. Two walks, W2 (token 7) holding queue Q and wanting thread B, and W3 (token 9) holding B and wanting Q: W2 is older, so it waits for B; W3 is younger, so it should give B up, but Q is a `SpinLock` and has no such answer, so W3 waits too, and neither moves. With Q a `ChainSpinLock`, W3 is told to back off, drops B, and W2 goes on. Every lock a walk can meet has to be one that can say it.

**Change**
Before, in `WaitQueueBase`:

```cpp
lockdep::Lock<sync::SpinLock> m_lock{lockdep::lock_class<struct WaitQueueLock>()};
```

After:

```cpp
lockdep::Lock<sync::ChainSpinLock> m_lock{lockdep::lock_class<struct WaitQueueLock>()};
```

and each `Guard<SpinLock, IrqSave>` on a queue's lock is `Guard<sync::ChainSpinLock, IrqSave>`. Nothing else moves: a queue lock taken as a `Guard` draws a token and waits, as a PI lock does since the change above, and the order PI lock then queue lock then run-queue lock is the same.

**Reference**
Zircon's `WaitQueueBase` is a `ChainLockable` (`zircon/kernel/include/kernel/wait.h`), and `OwnedWaitQueue::LockPiChainCommon()` takes a thread's lock and its queue's alternately (`zircon/kernel/kernel/owned_wait_queue.cc`).

**Verification**
`boot_check.py --out out/pi`: dbg and rel PASS, host tests 186 passed, ktest 110 passed, 0 failed, 17 skipped. `--out out/pi-fair --no-tests`: dbg and rel PASS.

**Deliberately not done**
- A site that takes a PI lock and then waits for an owned queue's lock (the timeout, kill and re-key paths of a thread parked on one; and `Mutex`'s slow path, which walks the chain from there once PI is wired) still takes it with a plain acquire, which waits and never backs off. That is safe while only plain acquires exist, and not once a walk holds an older token: the walk can wait for the thread lock such a site holds while the site waits for the queue lock the walk holds. A plain `WaitQueue` (`Event`, `Semaphore`, `RwLock`) ends every chain at itself, so a walk that holds its lock waits for nothing after it, and those sites cannot deadlock with one. The sites that can are made able to back off when the walk is wired in.
- The cost. Every queue lock is now one more token drawn from the shared counter on the block and wake paths (`docs/repairs/261215/kernel-sync.md`, item 2). Not measured on those paths.

**How it was found**
The user's choice of option A on the question "should the queue lock become a chain lock too" (2026-12-15), after the example above.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why can a walk that holds a thread lock never simply wait for a `SpinLock` queue lock?
- Which locks does a site that holds a PI lock and takes a queue lock hold, and why is it safe today and not once a walk uses an older token?
- What does a queue lock cost now that it did not, and where is that recorded?

## A walk down the inheritance chain takes each node's lock under one token and gives way to an older walk (2026-12-15)

**Files**
- `kernel/include/ours/sync/chain_spin_lock.hpp`, `kernel/kernel/sync/chain_spin_lock.cpp` — `ChainSpinLock::acquire_in_chain(Token)` and `held_token()`
- `kernel/include/ours/task/owned_wait_queue.hpp`, `kernel/kernel/task/owned_wait_queue.cpp` — `lock_pi_chain_common<Behavior>()`, `unlock_pi_chain_common()` and `next_in_pi_chain()`, in place of the two empty stubs; `LockingBehavior` and `PiChainLock`
- `kernel/tests/pi_chain_test.cpp`, `kernel/tests/BUILD.gn` — six tests, `PiChain.*`
- `.agents/skills/kernel-design/references/task.md` — the decisions

**Symptom**
None; the third step of priority inheritance for `Mutex`. Nothing outside the tests calls the walk yet, so a boot does the same as before.

**Cause**
Adding or removing an inheritance edge has to hold every lock on the chain before it writes anything, and the chain is found one pointer at a time: the queue a thread is blocked on, then that queue's owner, then the queue the owner is blocked on. `lock_pi_chain_common()` was a stub that tried one lock and did nothing with the answer, and `unlock_pi_chain_common()` an empty function.

**Change**
`acquire_in_chain(token)` is one attempt per answer: `Ok` (held, and counted as a spin lock held), `Retry` is waited out because the holder is younger, and `Backoff` and `Cycle` are returned for the walk to act on.

`lock_pi_chain_common<Behavior>(start)` reads the token out of `start`'s lock (the caller holds it, however it took it) and follows the chain after it, one lock at a time, each next pointer read under the lock of the node before:

```cpp
while (next_thread != nullptr || next_queue != nullptr) {
    // take the lock of the next node under |token|; Ok moves on to its
    // successor: a thread's blocking queue, a queue's owner
    ...
    if constexpr (Behavior == LockingBehavior::StopAtCycle) {
        if (result == Result::Cycle) {
            return PiChainLock{Result::Ok, node};   // held up to the node before it
        }
    }
    unlock_pi_chain_common(start, node);            // Backoff, or a refused cycle
    return PiChainLock{result, nullptr};
}
```

`unlock_pi_chain_common(start, stop_point)` releases what the walk took after `start`, in the order it took them, reading each node's successor before releasing the node and checking the successor before touching it. It stops at the stop point, at `start` (a loop comes back to it, and it is the caller's), and at the first lock not held under the walk's token, which is where a walk that gave way stopped and where a loop that closes on a middle node meets a lock it already released.

Both cycle behaviours exist because the user chose both (2026-12-15): `RefuseCycle` returns `Cycle` with the chain put back, `StopAtCycle` ends the walk at the loop and names the node in `PiChainLock::cycle_at`.

A walk never releases `start`: a caller that holds it through a `Guard` would release it twice. On `Backoff` the caller lets go of everything it holds and begins again under the same token, which is what makes the walk older at each try.

The walk's locks do not go through lockdep: it reports a lock of the class `ThreadPiLock` taken under another of the same class as a cycle, and the token order is what rules one out. A `Guard` on a lock the walk holds, under lockdep, is unchanged.

**Reference**
Zircon's `OwnedWaitQueue::LockPiChainCommon()` and `UnlockPiChainCommon()` with `LockingBehavior::{StopAtCycle, RefuseCycle}` (`zircon/kernel/kernel/owned_wait_queue.cc`), and `ChainLock::AcquireOrResult()` for the lock. Departures: the walk reads its token from the lock it starts at instead of the thread's transaction, and neither function releases `start`, where Zircon's release does.

**Verification**
`PiChain.*`, six tests, with three parked threads on three owned queues, so the chain is real:
- the whole chain is taken under one token, and put back, from a thread and from a queue;
- a stop point leaves the rest held, and a second release from the stop point puts that back;
- a loop to the first node and to a middle node, refused and stopped at;
- a lock held by an older token makes the walk give way and leaves only its first lock;
- `OppositeWalksExcludeEachOther`: walks that take T0 then Q0, and Q0 then T0, from four CPUs, 3000 rounds each (about 20000 of them gave way in one run), increment a plain counter inside the chain and lose none.

To check that the last test can fail, I made `acquire_in_chain()` wait for an older holder as well as a younger one: both walks spun with interrupts off, and the lockup detector reported it. The change is not in the tree.

`boot_check.py --out out/pi`: dbg and rel PASS, host tests 186 passed, ktest 117 passed, 0 failed, 17 skipped. `--out out/pi-fair --no-tests`: dbg and rel PASS. clang-tidy: no finding in the changed lines.

**Deliberately not done**
- Nothing calls the walk. A site that holds a PI lock and waits for an owned queue's lock (the timeout, kill and re-key paths of a thread parked on one, and `Mutex`'s slow path) never gives way, and an older walk that waits for its PI lock while it waits for the walk's queue lock is a deadlock (`docs/repairs/261215/kernel-sync.md`, item 3). Those sites have to be able to back off first. Corrected on the same day: this and the entry above first named `Event` and `Semaphore` too, whose queues are plain and end the chain.
- No edge is added or removed and no profile propagates: `begin_propagate()` and `complete_propagate()` are still stubs.
- `assign_owner()` still calls `unlock_pi_chain_common()` on locks it never took, and would now trip the assertion that `start` is held. It has no caller; the next step rewrites it.
- The reserved token a reschedule runs under, and the `ChainLockTransaction` of `kernel/lib/kconcurrent`: the walk takes its token as an argument.

**How it was found**
The user's choices of 2026-12-15 on the three questions put with this step: the queue lock a chain lock (1A), both cycle behaviours (2B), an explicit token that bypasses lockdep inside a walk (3A).

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why does a walk read its token from the lock it starts at, and what would go wrong if it drew a new one?
- Why does `unlock_pi_chain_common()` stop at the first lock that is not held under the walk's token, and what does it do about a chain that loops back to `start`?
- Which sites make it unsafe to call the walk from the `Mutex` slow path today, and what must change in them first?

## A wake aimed at one parked thread gives way to an older walk instead of waiting for the queue (2026-12-15)

**Files**
- `kernel/include/ours/task/wait_queue_base.hpp`, `kernel/kernel/task/wait_queue_base.cpp` — `unpark_thread()` is `try_unpark_thread()`, which answers false when the queue's lock is held; `dequeue_waiter()` is `dequeue_waiter_locked()`; `handle_timeout()` retries; `unpark_give_ways()`
- `kernel/include/ours/task/thread.hpp`, `kernel/kernel/task/thread.cpp` — `suspend_or_kill()` retries `try_suspend_or_kill()`
- `kernel/tests/wait_queue_test.cpp` — `WaitQueue.ATimeoutGivesWayToAnOlderWalk` and `WaitQueue.ASuspendGivesWayToAnOlderWalk`
- `docs/repairs/261215/kernel-sync.md`, `.agents/skills/kernel-design/references/task.md` — item 3 narrowed, the decision

**Symptom**
None today; the walk of the previous entry is not called yet. It is the step that has to come before it: once a walk holds a queue's lock and reaches for the PI lock of a thread parked on it, the two ways of waking that one thread deadlock with it.

**Cause**
`handle_timeout()` and `Thread::suspend_or_kill()` hold the parked thread's PI lock and then take the queue's, through `unpark_thread()` and `dequeue_waiter()`, with a Guard, which waits. A walk that starts at the queue takes it first and then the thread, the other way round. A walk older than the wake waits for the PI lock the wake holds, and the wake waits for the queue lock the walk holds. A lock gives way to an older holder only when it is asked through a token, and the wake never was.

**Change**
The wake no longer waits for the queue while it holds the thread's lock. `try_unpark_thread()` makes one `try_acquire()` of the queue's lock and answers false if it is held, having done nothing; true when the thread was woken, and equally when it was no longer in the queue, which is a notify or a timeout that got there first and owns the wake.

On false the caller lets go of the PI lock and begins again from looking at the thread, because anyone may have woken it in between:
- `handle_timeout()` loops over `trylock_or_cancel()`, the read of the thread's queue, and the attempt. A thread cannot have parked again between two rounds: it would have to run, and its first act on running is `Timer::cancel()`, which waits for this handler; and `trylock_or_cancel()` gives up once cancel has marked the timer.
- `suspend_or_kill()` is now a loop over `try_suspend_or_kill()`, the old body returning whether it finished. The signal it sets first is the same on every round, so setting it again is harmless.

The older walk takes the PI lock the next time the wake has let go of it, finishes, and the next round finds the queue free, or the thread gone from it. A site that never waits while it holds a lock cannot be one end of a deadlock, whatever the walk does; this is the whole argument, and it does not need the site to have a token. `unpark_give_ways()` counts the rounds that met a held queue, over all queues, one relaxed `fetch_add` on a path that is already the slow one.

The queue's lock taken by the try is not told to lockdep, which learns an order from locks that are waited for; the same order is still recorded wherever a thread parks (its PI lock, then the queue's), and the analysis is off on `try_unpark_thread()` for the reason it is off in `handle_timeout()`.

**Reference**
Zircon avoids the case by order: `OwnedWaitQueue::BlockAndAssignOwner()` takes the queue's lock first and the thread's second, inside `ChainLockTransaction::UntilDone`, which retries the whole on a back-off. This change keeps the order of this tree (the thread's lock outer) and makes the inner acquisition a try, which is the cheaper of the two options put to the user on 2026-12-15 (B); the other, a token kept by the site with `acquire_in_chain()` on both locks (A), is what Zircon's retry amounts to.

**Verification**
`WaitQueue.ATimeoutGivesWayToAnOlderWalk` and `WaitQueue.ASuspendGivesWayToAnOlderWalk`, on 4 CPUs: a waiter parked on an owned queue on CPU 1; a walk on CPU 0 draws a token, takes the queue's lock and spins with interrupts off until the wake has met it, then takes the waiter's PI lock under that token; the wake is the waiter's own timer in one and a `suspend()` from a third thread in the other. Both wakes gave way (6 rounds and 1 in one run), the walk got the PI lock under its own token, and the waiters came back with `TimeOut` and `InternalIrqRetry`.

To check that the tests can fail, I put a waiting `acquire()` back in `try_unpark_thread()`: the walk spun on CPU 0 with interrupts off holding one lock, the wake spun on CPU 1, and the lockup detector reported both and rebooted. The change is not in the tree.

`boot_check.py --out out/pi`: dbg and rel PASS (48 and 46 passed), host tests 186 passed, ktest 119 passed, 0 failed, 17 skipped. `--out out/pi-fair --no-tests`: dbg and rel PASS. clang-tidy: no finding in the changed lines.

**Deliberately not done**
- `Mutex::acquire_slowpath()` and `OwnedWaitQueue::park_and_assign_owner()` hold the running thread's PI lock and then take the queue's with a Guard, and are walks themselves once PI is wired. Their shape is not known until the walk is called from them, so they change then (item 3 of `docs/repairs/261215/kernel-sync.md`, now narrowed to them).
- `Scheduler::Pi::common()` calls `update_parked_thread_effective_profile()` after asserting the queue's lock is held, and that function takes the lock itself. Nothing calls `common()`; the propagation step rewrites it, and it was not touched.
- A kept token (A) was not built. A wake can starve in principle: a queue that is held every time it is tried. `unpark_give_ways()` is what would show it; if it does, the site takes its token the way a walk does and each round is older than the last.
- Event, Semaphore and RwLock: their queues end every chain, so a walk that holds one waits for nothing after it.

**How it was found**
Reading the sites that take a PI lock and then a queue lock for the previous entry's repair item 3, then separating the ones that wait on an owned queue from the ones on a plain queue.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why can a wake that holds a thread's PI lock and makes one attempt at the queue's lock never be one end of a deadlock, when the same wake with a waiting acquire can?
- Why is it safe for `handle_timeout()` to let go of the PI lock between rounds, and what would be wrong if the thread could park again meanwhile?
- What would show that a wake starves, and what is the change if it does?
