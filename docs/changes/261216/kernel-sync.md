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
