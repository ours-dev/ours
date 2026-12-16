# kernel-sync changes

## A thread parks on an owned queue and names its owner in one chain transaction (2026-12-16)

**Files**
- `kernel/include/ours/task/owned_wait_queue.hpp`, `kernel/kernel/task/owned_wait_queue.cpp` — `park_and_assign_owner(curr, new_owner, ...)` and its halves `lock_for_park_and_assign_owner_or_backoff()`, `lock_for_park_and_assign_owner_locked()`, `park_and_assign_owner_locked()`, `cancel_park_and_assign_owner_locked()`; `lock_for_owner_replacement()` and `assign_owner()` written; the walk reads a thread's queue again once it holds it; `PiChainLock` says whose the loop's node is
- `kernel/include/ours/sync/chain_spin_lock.hpp`, `kernel/kernel/sync/chain_spin_lock.cpp` — `acquire_first_in_chain()`, `try_acquire_in_chain()`
- `kernel/tests/pi_chain_test.cpp` — five `PiPark.*` tests, `PiChain.AWalkEndsAtAThreadAWakeTookOff`, a refused loop into the middle in `PiChain.ALoopIsRefusedOrStoppedAt`
- `kernel/tests/chain_spin_lock_test.cpp` — `ChainSpinLock.TheFirstLockOfAWalkWaitsForAnyHolder`
- `docs/repairs/261215/kernel-sync.md`, `.agents/skills/kernel-design/references/task.md` — items 4 and 5 fixed, item 3 narrowed, two new items, the decisions

**Symptom**
None; the fifth step of priority inheritance for `Mutex`. Only the tests park with an owner, so a boot does the same as before.

**Cause**
The park could not add its edges: `lock_for_park_and_assign_owner_or_backoff()` returned the owner it was given and took nothing, `lock_for_owner_replacement()` was empty, and `assign_owner()` called `unlock_pi_chain_common()` on locks it never took. Two holes in the walk came with it (repair items 4 and 5 of 2026-12-15): it read a thread's queue under the thread's lock alone, which a notify changes under the queue's lock alone, and it named the node a loop closes on without saying whose lock that is.

**Change**
The park is one chain transaction under a token the caller keeps across attempts (`park_and_assign_owner()` with an owner keeps it itself):
- the parking thread's PI lock, with the new `ChainSpinLock::acquire_first_in_chain()`, which waits whoever holds it, since nothing else is held yet;
- the queue's lock with `acquire_in_chain()`;
- `lock_for_owner_replacement()`: the new owner's PI lock and the chain after it (a loop there refuses the owner), then the old owner's and its chain, which stops where it meets the new one or the parking thread, taken without waiting for anybody (below). Three cases, by what happens to the owner: it stays (its chain is taken, and a chain that comes back to the parking thread lets the owner go instead), a new one, or none;
- on `Backoff` anywhere, everything taken is let go, the PI lock included, and it begins again under the same token.

With all of it held, `park_and_assign_owner_locked()` removes the old owner (carrying the loss down its chain and letting go of it), enqueues the thread and adds its edge, adds the new owner (carrying the queue's weight, the thread's with it, down the new chain), lets go of everything but the thread's PI lock and parks. The PI lock is held again after the park and let go there. `cancel_park_and_assign_owner_locked()` lets go of the chains and writes nothing, for a caller that finds under the queue's lock that it need not park. `assign_owner()` is the same transaction from the queue's lock, and answers `Status::BadState`, changing nothing, for an owner whose chain comes back to the queue.

The user's decisions of 2026-12-16 ("按推荐做", the four recommended options):
- the parking thread's PI lock before the queue's, which is the direction a walk goes, so the sites that cannot back off keep one order; Zircon takes the queue first;
- the walk reads a thread's queue again once it holds the queue, and a thread a wake took off it in between ends the chain: the walk lets go of the queue and stops at the thread. The other option, the wake taking the thread's PI lock before it dequeues, would have changed the order `Mutex::release_slowpath()` publishes the new owner in;
- an owner that would close a loop is left out silently by a park, which never fails for it, and is an error for `assign_owner()`;
- this step builds and tests the transaction; `Mutex` keeps the edge-less park until the wake takes an edge back under the chain.

The old owner's chain is taken without waiting (`take_without_waiting()`, `lock_pi_chain_common(..., Waiting::Never)`, on `ChainSpinLock::try_acquire_in_chain()`): a lock anybody holds, younger or older, sends the whole transaction back. The first version waited for a younger holder there, as a walk does, and an adversarial review of it found two deadlocks. Both come from holding one chain while waiting for another, which no single walk does, because the end of the first chain can be a lock that a site that never gives way is waiting for:
- the end is a thread that is ready to run, and a CPU is switching to it: `Scheduler::pick_and_lock_next_thread()` spins on that thread's PI lock holding its running thread's, and the running thread is the old owner, or on its chain;
- the end is a plain `WaitQueue`, an `Event`'s, and the old owner is entering a wait on it: `Event::wait_etc()` holds its PI lock and waits for the queue's with a Guard.

Either holder is younger than the transaction, so the transaction waited for it, and it waited for the transaction. A single walk is safe because a ready or running thread, or a plain queue, is only ever its last lock, after which it waits for nothing. The other cure, Zircon's, is a reserved token that makes the switching CPU older than every transaction, and every wait a transaction; neither exists here.

`PiChainLock` now carries `walk_took_cycle_node` and `stop_point()`. The walk counts the locks it holds and, at a loop, looks along them for the node. Without it, a refused loop that closed on a node in the middle released the walk only up to that node and left it and everything after it held: a leak the old tests did not reach, because their refused loop closed on the first node.

**Reference**
Zircon's `OwnedWaitQueue::BlockAndAssignOwner()`, `BlockAndAssignOwnerLocked()`, `TryLockForBAAOOperationLocked()`, `CancelBAAOOperationLocked()`, `LockForOwnerReplacement()`, `AssignOwnerCommon()` (`zircon/kernel/kernel/owned_wait_queue.cc`) and `ChainLock::AcquireFirstInChain()`. Departures: the order of the first two locks, as above; the walk's re-read of the blocking queue, where Zircon guards the pointer with the thread's lock; no `can_own_wait_queues_` check yet (repair item 5); `assign_owner()` takes the queue's lock with a kept token where Zircon's transaction does the same through `ChainLockTransaction`.

**Verification**
New tests, all passing:
- `PiPark.AParkAddsItsWeightAndTheOwnerCarriesIt`: a parker names the head of a weighted three-thread chain as the owner of a queue outside it, a second names the same owner, the owner is replaced by the tail (the old chain meets the new one there), a waiter of the queue is refused as its owner, and the owner is taken away; after each, every figure of the chain equals the one worked out from the edges.
- `PiPark.AnOwnerThatWouldCloseALoopIsLeftOut`: the parker owns the tail queue, so the chain from the head comes back to it; parking under the head as the kept owner leaves the queue without one, a second parker naming the head is refused, and `assign_owner()` answers `BadState`.
- `PiPark.ACancelledParkLeavesNothingHeld`: the old owner on the new owner's chain, and the old chain meeting the new owner; the stop point is where they meet, the whole chain is held, and the cancel leaves only the queue held.
- `PiPark.AParkGivesWayToAnOlderWalk` (two CPUs): an older walk holds the queue and waits for the parker's PI lock; the parker gave way (133 times in the last run), the walk took the lock, and then the parker parked.
- `PiPark.TheOldOwnersChainIsNeverWaitedFor` (two CPUs, two rounds): a site with a younger token holds a lock of the old owner's chain, its head (T2) in one round and the node after it (Q2) in the other, and by tries only waits for the queue that ends the new owner's chain; the transaction backs off (2 attempts each), the site gets its queue, and the transaction then locks everything.
- `PiChain.AWalkEndsAtAThreadAWakeTookOff` (two CPUs): a notify takes T0 off its queue while a walk from T0 waits for the queue's lock; the walk ends holding T0 alone.
- `PiChain.ALoopIsRefusedOrStoppedAt` asks whose the loop's node is, and refuses a loop into the middle leaving only the first lock held.
- `ChainSpinLock.TheFirstLockOfAWalkWaitsForAnyHolder` (two CPUs): the first lock of a walk is waited for under an older holder and under a younger one.

To check that the tests can fail, I broke one thing at a time, and put each back byte for byte: without the re-read the walk took all six locks of the chain and the counter did not move; with the park waiting for the queue it gave way 0 times and the walk never got its lock; with `walk_holds()` always false the loop into the middle was misreported and left locks held; keeping an owner whose chain loops back to the parker made the weight go round for ever, and the lockup detector stopped the kernel; letting the old owner's head wait again, and then only the walk after it, made the transaction hold the queue in one attempt until the site gave up after two seconds, in the round that holds that node.

`boot_check.py --out out/pi`: dbg and rel PASS (48 and 46 passed), host tests 186 passed, ktest 130 passed, 0 failed, 17 skipped. `--out out/pi-fair --no-tests`: dbg and rel PASS. clang-tidy: no finding in the changed files.

**Deliberately not done**
- The wake still takes a waiter's edge back under its PI lock alone (repair item 4), so only the tests park with an edge, and they take it back before they wake the thread. That is the `Mutex` step, with the hand-off's lock order.
- `Mutex` is not wired: its slow path keeps the edge-less park and waits for the queue's lock under its PI lock (repair item 3, narrowed).
- A thread that exits while it owns queues leaves them pointing at it, and nothing refuses an exiting thread as an owner (repair item 5, found here).
- The PI lock of the park is taken by hand rather than through a Guard, because a Guard cannot take a lock under a token it keeps; lockdep does not see it, as it does not see a walk's locks.
- The cost of a park's transaction is not measured. The user's rule is that performance comes after the feature.

**How it was found**
The step's own work. The leak of a refused loop into the middle was found writing `walk_holds()`, and the exiting owner when the first version of a test woke a parker that still owned a queue. The two deadlocks of the old owner's chain, and three test flaws (a walker that spun with interrupts off on the CPU the test thread could be on, the same in the first-lock test, and a queue freed while a parker that had not come back still pointed at it), were found by an adversarial review of the first version (three reviewers by lens, then checked against the code); a second pass over the fix found the new test covered only the old chain's head, and that the first-lock test's look at the lock depended on 20 ms of wall time, both since fixed.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why must the old owner leave the queue before the parking thread's edge is added, when the old owner is the parking thread itself?
- Why can the walk trust a queue it comes back to (a loop) without reading the thread's queue again, but not one it has just taken?
- Why may a single walk wait for a younger holder, while the second chain of an owner replacement may not wait for anybody?

## A mutex lends its waiters' weight to its owner and hands it off in one chain transaction (2026-12-16)

**Files**
- `kernel/kernel/sync/mutex.cpp`, `kernel/include/ours/sync/mutex.hpp` — `acquire_slowpath()` and `release_slowpath()` are chain transactions under a kept token; `~Mutex()` waits until the queue's lock is free; `give_ways()` for the tests
- `kernel/include/ours/task/owned_wait_queue.hpp`, `kernel/kernel/task/owned_wait_queue.cpp` — `lock_for_wake_operation_locked()`, `wake_threads_locked()`, `wake_threads()` and `WakeOption` replace `lock_for_notify_operation()`, `notify_threads()` and `NotifyOptions`; the halves `park_and_assign_owner_preamble_locked()`/`_postamble()` go; the edge-less park takes its locks under a token and gives way
- `kernel/include/ours/task/wait_queue_base.hpp`, `kernel/kernel/task/wait_queue_base.cpp` — `try_unpark_thread()` walks from the thread and takes the edge back under the chain; `wake_dequeued_thread_locked()` no longer writes the chain
- `kernel/kernel/task/scheduler_pi.cpp`, `kernel/include/ours/task/scheduler.hpp` — `on_thread_profile_changed()` asks for a reschedule when a change may change who runs
- `kernel/tests/pi_chain_test.cpp` — `PiWake.*`, `MutexPi.*`; `PiChain.AWalkEndsAtAThreadAWakeTookOff` on a plain queue; the parkers wait after their park until let go
- `docs/repairs/261215/kernel-sync.md`, `.agents/skills/kernel-design/references/task.md` — items 3 and 4 fixed, the decisions

**Symptom**
None; the sixth step of priority inheritance for `Mutex`. Before it, a thread that held a mutex a heavier thread waited for ran at its own weight, which is the inversion `inversion.bench` measures (`docs/perf/261215/priority-inversion.md`); the measurement after this step is the next step.

**Cause**
The pieces existed and were not connected, for two reasons that each made connecting them unsafe:
- The wake took a waiter's edge back with only the waiter's PI lock held. `lock_for_notify_operation()` dequeued under the queue's lock, the caller let the queue go, and `notify_threads()` took the waiter's PI lock and called `begin_propagate(thread, queue, REMOVE_SINGLE_EDGE_OP)`, which writes the queue's `m_ipv` and every figure down the owner's chain. None of those locks were held. A waiter with an edge would have made that a set of unsynchronised writes to figures other CPUs change under their locks (repair item 4). So `Mutex` parked without an edge.
- The slow path held its PI lock with a Guard and then waited for the queue's lock with another Guard. A lone acquisition draws the youngest token and never gives way, so an older walk that held the queue and waited for that PI lock waited for ever (repair item 3). Walks never went through a mutex's queue while it parked without an edge, which is the only reason it never happened.

**Change**
The acquire's slow path, after the spin, is one transaction under a token it keeps:

```cpp
// before
Guard<sync::ChainSpinLock, IrqSaveAndPreemptDisable> pi_guard{current_thread->get_pi_lock()};
Guard<sync::ChainSpinLock, IrqSave> queue_guard{m_waiters.get_lock()};
// ... CAS Contended ...
m_waiters.park_and_assign_owner_preamble_locked(current_thread, ...); // no edge, no owner

// after
pi_lock.acquire_first_in_chain(token);
if (queue_lock.acquire_in_chain(token) != Ok) { pi_lock.release(); give_way(); continue; }
// ... CAS Contended, or take an Available mutex ...
auto *const owner = get_holder_from(old_mutex_state);
auto const locked = m_waiters.lock_for_park_and_assign_owner_locked(current_thread, owner);
if (!locked) { queue_lock.release(); pi_lock.release(); give_way(); continue; }
m_waiters.park_and_assign_owner_locked(current_thread, infinite, *locked, Interruptible::No);
```

Contended is set before the owner's chain is taken, because it is what keeps the owner the owner, and alive, until it takes the queue's lock: the owner's PI lock is reached through the pointer in the state word. A contender that backs off leaves Contended set, as Zircon's does, and the owner's release then goes through the slow path and finds nobody to wake.

The release is the other transaction, in the order the user chose (2026-12-16, decision 2, Zircon's): the queue's lock with `acquire_first_in_chain()` under a kept token; `lock_for_wake_operation_locked(1)`, which walks the old owner's chain from the queue (the releasing thread itself, which runs) and then takes the front waiter's PI lock without waiting; the new state is published; `wake_threads_locked(AssignOwner)` takes the old owner's edge away and lets go of its chain, takes the waiter off the queue and its edge back, gives it the queue if others still wait, wakes it, and lets go of its lock; the queue's lock goes last.

```cpp
// before: dequeue and publish under the queue's lock, then, with it let go,
// notify_threads() -> wake_dequeued_thread() -> begin_propagate(REMOVE) with
// only the waiter's PI lock held.

// after
queue_lock.acquire_first_in_chain(token);
auto threads = m_waiters.lock_for_wake_operation_locked<Thread::UnparkList>(1, hook);
if (!threads) { queue_lock.release(); give_way(); continue; }
publish(new_owner | (m_waiters.size() > 1 ? Contended : 0));   // or Available
m_waiters.wake_threads_locked(ustl::move(*threads), hook, WakeOption::AssignOwner);
queue_lock.release();
```

Whether the waiter's PI lock is waited for depends on what the old owner's chain holds, because the chain is held by then:
- No owner, or the owner is the running thread (a mutex's release, always): the wake holds no thread another CPU may be switching to, since the running thread is on no run queue and its own CPU, with preemption off, does not switch away from it. The waiter's lock is waited for if a younger walk holds it, as Zircon's `AcquireOrBackoff()` does.
- Any other owner: `wake_threads()` serves any caller, and the owner's chain may end in a thread ready on another CPU. That CPU may be switching to it from a waiter on its way into the park: `pick_and_lock_next_thread()` spins on the owner's PI lock holding the waiter's, and gives way to nobody, so a wake that held the owner and waited for the waiter would wait for ever. The waiter's lock is taken without waiting, as the old owner's chain of a park is (entry above).

The first version took the waiter's lock without waiting in every case, and the review found what that costs: a walk that starts from the waiter's PI lock under a token drawn afresh at every attempt (`override_thread_base_profile()`, `handle_timeout()`, `suspend_or_kill()`) is always younger than the release and backs off at the queue, while the release backed off from it at the waiter's lock whatever its age. Neither side grew older by retrying, so nothing but timing ended it: a livelock, unlikely and unbounded. Waiting for a younger holder lets the older side win again. The waiter stays in the queue until the writing half, so a wake that backs off has nothing to put back.

The timeout's and the suspend's wake (`try_unpark_thread()`, the caller holding the thread's PI lock under a lone token) now walk from the thread: its queue, and for an owned queue the owner's chain after it, waiting for a younger holder and answering false for an older one. With the chain held, the thread is taken off and its edge back, and only then is the queue let go. A plain queue ends the walk and has no edge, so its wakes change only in that they wait for a younger holder of the queue where they made one attempt; no holder of a plain queue's lock waits for a PI lock (checked over every `get_pi_lock()` site). `wake_dequeued_thread_locked()` writes nothing of the chain any more, and asserts that the waiter's record is zero.

Every wake of an owned queue now holds the waiter's PI lock when it dequeues it, so a thread's blocking queue, read under its PI lock, stays right for an owned queue. `override_thread_base_profile()` turns its re-check into an assertion; the walk's re-read is kept for plain queues, whose notify still dequeues under the queue's lock alone. `PiChain.AWalkEndsAtAThreadAWakeTookOff` is rewritten on a plain queue for that reason: the race it tests cannot happen on an owned one any more.

The release lets go of the queue's lock after it has woken the new owner, and the new owner may release the mutex by its fast path, which never takes the queue's lock, and free it. `~Mutex()` waits until the queue's lock is free and then fences, as Zircon's does (decision 3). It also covers a hole that predates this step: the release used to publish Available under the queue's lock and let go afterwards, and a fast-path acquire, release and free could land in between.

`Scheduler::on_thread_profile_changed()` asks the thread's CPU for a reschedule (`reschedule_mask()`) when a ready thread now weighs more, or the running thread less (decision 4). Without it, a boosted owner waits for its CPU's next tick to be considered, and that tick would be most of what the next step measures.

A wake that assigns the owner wakes one thread (`ASSERT` in `wake_threads()` and `wake_threads_locked()`), as Zircon's `WakeThreadAndAssignOwner()` does: with two, the first would own the queue, the second's edge, taken back, would carry its loss into the first after its lock was gone, and then the second would be made an owner too. A thread that acquires a mutex it already holds stops at a `DEBUG_ASSERT` in the slow path, where it used to park in its own queue for good, as Zircon's `Mutex` panics there.

The edge-less three-argument park takes its locks as the park with an owner does, so it gives way too; only the tests use it, to build chains by hand. `disown_all_queues()` is the one site left that holds a PI lock and waits for an owned queue's lock, and nothing calls it (repair item on an exiting owner).

The user's decisions of 2026-12-16 ("按推荐做"): all three wakes take the edge back under the chain (1); the release is one transaction in Zircon's order, waking under the locks (2); the destructor waits for the queue's lock (3); a change of weight asks for a reschedule (4). Two details differ from the introduction given for them: the queue's lock is let go last, not first, because the destructor's wait depends on it; and the waiter's lock is waited for only when the owner is the running thread or there is none, for the reasons above.

**Reference**
Zircon's `Mutex::AcquireContendedMutex()`, `Mutex::ReleaseContendedMutex()` and `Mutex::~Mutex()` (`zircon/kernel/kernel/mutex.cc`); `OwnedWaitQueue::LockForWakeOperationOrBackoff()`, `LockForWakeOperationLocked()`, `TryLockAndMakeWaiterListLocked()` and `WakeThreadsLocked()` (`zircon/kernel/kernel/owned_wait_queue.cc`); `WaitQueueBase::UnblockThread()` and the timeout handler in `zircon/kernel/kernel/wait.cc`; `Thread::SuspendOrKillInternal()` in `zircon/kernel/kernel/thread.cc`. Departures: the waiters' locks without waiting when the owner is neither absent nor the running thread, as above; the waiters left in the queue until the write, where Zircon takes them out and puts them back; the timeout's walk from a thread whose lock was taken alone, under that lock's token, where Zircon runs a transaction.

**Verification**
New tests, all passing:
- `PiWake.ATimeoutAndASuspendTakeTheEdgeBackUnderTheChain`: two parkers name the head of the weighted chain as the owner of a queue outside it; one parks with a deadline (one second from when it parks) and times out, the other is suspended. After each, the parker's record is zero, the queue weighs what still waits in it and keeps its owner, and every figure of the chain equals the one worked out from the edges. The debug build checks every node the wakes write.
- `PiWake.AHandOffMakesTheWokenThreadTheOwner`: a wake that assigns the owner takes the head away, gives the queue to the thread it woke, which inherits what the other parker weighs; the second wake leaves the queue with no owner and the first thread with nothing inherited.
- `MutexPi.TheOwnerCarriesItsWaitersWeightUntilItHandsOff`: the test's thread holds a mutex two heavier threads wait for and carries the sum of their weights; on release it carries nothing, the mutex, the queue and the second waiter's weight go to the first, and on its release to the second, with the queue left without an owner.
- `MutexPi.TheSlowPathGivesWayToAnOlderWalk` (two CPUs, repair item 3's acceptance): an older walk holds the mutex's queue; 50 ms after the contender begins its acquire, it takes the contender's PI lock under its older token while still holding the queue, with the contender running its slow path, which it can only do because the slow path gave its PI lock back (it gave way 55903 times in the last run, spinning with the queue held).
- `PiChain.AWalkEndsAtAThreadAWakeTookOff`, rewritten on a plain queue: the walk ends at the thread and holds nothing of the queue.
- The parkers of `PiPark.*` are woken by the new wake, which takes their edges back itself (repair item 4's acceptance: no test takes an edge back first).

The suites `PiWake`, `MutexPi`, `PiChain`, `PiPark`, `PiPropagate`, `WaitQueue`, `ChainSpinLock`, `MutexStress`: 28 tests, all passing under `SMP=4`.

To check that the tests can fail, I broke one thing at a time and put each back byte for byte: without the timeout's and the suspend's edge taken back, the new assertion in `wake_dequeued_thread_locked()` stopped the kernel in `PiWake`; with the slow path waiting for the queue holding its PI lock, the give-way test failed all three checks after two seconds (it hung, in the first version of the test, which the review found); with the release waking with `WakeOption::None`, the hand-off test found the queue without the woken owner and its weight.

`boot_check.py --out out/pi`: dbg and rel PASS (48 and 46 passed), host tests 186 passed, ktest 134 passed, 0 failed, 17 skipped. `--out out/pi-fair --no-tests`: dbg and rel PASS. clang-tidy: no finding in the changed files.

**Deliberately not done**
- A waiter whose weight changes is not moved in the queue: the queue orders its waiters by a deadline taken when they enqueue (`Pi::common` and its repair items).
- A thread that exits while it owns queues still leaves them pointing at it, and `disown_all_queues()`, which would fix it, still waits for a queue's lock under a PI lock (repair item on an exiting owner).
- The gain is not measured; the user's rule is that performance comes after the feature, and the measurement is the next step.
- A wake with `WakeOption::None` takes the owner away even when others still wait, as Zircon's does; nothing but the tests uses it.

**How it was found**
The step's own work. The deadlock of a wake that held a ready owner and waited for a waiter was found while reading `pick_and_lock_next_thread()` against Zircon's lock order, before any code. An adversarial review of the first version (three reviewers by lens, then a verifier against the code) found five things, all fixed: the livelock above (confirmed); `AssignOwner` with more than one thread (confirmed, latent); the silent recursive acquire (confirmed, older than this step); the give-way test taking a global counter's move as proof, which let it pass without the give-way and hang with the old code (plausible); and the timed parker's deadline starting before the test's handshake (plausible). A re-check of the fixes found them sound, and two small things, both since fixed: the reason the recursive-acquire assertion's read cannot be stale was stated wrongly, and the give-way test could still be fooled by a contender more than 50 ms late, so the walker now counts from the contender's own start of the acquire.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why must a contender set Contended before it takes the owner's chain, and why may it leave Contended set when it backs off?
- Why does the release let go of the queue's lock last, and what would go wrong if it let go before waking the new owner?
- Why can the timeout's wake wait for a younger holder of the queue, while the release may not wait for anybody once it holds the old owner's chain?
