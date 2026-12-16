# kernel-sync outstanding repairs

## 1. `concurrent::ChainLock::acquire_first_in_chain()` traps when the holder is older

**Severity**
Medium: not reached today (nothing calls it), and a certain trap the first time a walk's first lock is taken while another transaction holds it.

**Symptom**
Latent, cannot be triggered today. It fires the first time a transaction takes the first lock of its walk and finds it held, which is any contended lock: the token it draws is younger than every token already issued, so `try_acquire()` answers `Backoff`, and `acquire_first_in_chain()` requires `Retry` (`detail::require(result == Result::Retry)`), so it traps in the release kernel too. The unit test does not meet it because its lock is never held when it is taken.

**Cause**
The comment says back-off is impossible with nothing held, and the code takes that to mean the answer cannot be `Backoff`. It can: what is impossible is *backing off*, which has nothing to release, so the right answer to `Backoff` there is to wait. Zircon's `AcquireFirstInChain()` spins on both and asserts only against a cycle.

**Change**
Spin on `Retry` and on `Backoff`, trap on `Cycle`; add a test that takes the first lock of a walk while it is held under an older token. The library is the submodule `system/lib/concurrent`, so it is a commit there and a bump of the gitlink here. `ChainSpinLock::acquire()` does not call it for this reason, nor does `ChainSpinLock::acquire_first_in_chain()`, which waits on both answers in this tree's own code (entry of 2026-12-16 in `docs/changes/261216/kernel-sync.md`); the library's function stays wrong for any other caller.

**Reference**
`zircon/system/ulib/concurrent/include/lib/concurrent/chainlock.h`, `ChainLock::AcquireFirstInChain()`.

**Acceptance**
A host test that holds a lock under token 1, then calls `acquire_first_in_chain()` under token 2 on another thread, releases, and sees it return.

## 2. Every acquisition of a thread's PI lock draws a token from one shared counter

**Severity**
Low: costs time and is not wrong. Not measurable on an emulator.

**Symptom**
A yield takes 43 more instructions than with a `SpinLock` for it (2282 to 2325 under round-robin, `docs/changes/261215/kernel-sync.md`), which is the cheap half. The other half is a `lock xadd` on one cache line that every CPU's every PI lock acquisition writes: a wake, a block, a yield, a tick, and, since the wait queue's lock became a `ChainSpinLock` too, every queue lock a block or a wake takes. On a machine with several CPUs it is a line that moves between them once per acquisition, which an instruction count and an emulator do not show.

**Cause**
`concurrent::ChainLockTokenGenerator` is one counter for the system, on purpose (two counters would be two orderings, and an edge between them could close a cycle). A lock taken alone has no use for the ordering, only for a unique token, since nothing it waits for can wait for it.

**Change**
Measure first, on hardware: the throughput of wakes and yields across all CPUs with the counter and without (a build whose `acquire()` uses a per-CPU value, which is fine for a lone lock and wrong for a chain). The candidates are a token a lone acquisition makes up from its CPU number and a per-CPU count, which is unique and ranked by nothing, so a chain walk that meets it must treat it as the oldest or youngest of all; and blocks of the global counter handed to each CPU, which keeps the order roughly by age and costs one atomic a block. Each needs the user's decision, as does whether to do it at all.

**Reference**
Zircon draws one token per transaction from a global counter and keeps a reserved range for the CPUs (`zircon/system/ulib/concurrent/include/lib/concurrent/chainlock_transaction_common.h`).

**Acceptance**
A report in `docs/perf/` with the raw samples of the baseline and of each candidate, from a machine with more than one real CPU.

## 3. The `Mutex` slow path and the edge-less park hold the running thread's PI lock and wait for an owned queue's lock, so they cannot give way to an older walk

**Severity**
Medium: not reached today, because nothing but the tests walks a chain through a queue these sites take. It becomes a deadlock once the `Mutex` queue joins the inheritance graph.

**Symptom**
Latent, cannot be triggered today. `Mutex::acquire_slowpath()` and the three-argument `OwnedWaitQueue::park_and_assign_owner()` hold the running thread's PI lock (a Guard) and then take the queue's lock with a Guard, which waits. An older walk that holds the queue and waits for that PI lock (the running thread owns a queue on the walk's chain) deadlocks with them. The park with an owner, `park_and_assign_owner(curr, new_owner, ...)`, gives way since the entry of 2026-12-16; the wakes of one parked thread since the entry of 2026-12-15.

A plain `WaitQueue` (`Event`, `Semaphore`, `RwLock`) is not affected: every chain ends at it, so a walk holding its lock waits for nothing after it.

**Cause**
The site takes the second lock with a plain `acquire()`, which draws a token younger than any holder and waits, never giving up the first. A walk gives way only to an older holder, and the site is the younger one that never does.

**Change**
The `Mutex` step: the slow path takes its locks as the park with an owner does, its own PI lock with `acquire_first_in_chain()` under a token it keeps, the queue with `acquire_in_chain()`, then `lock_for_park_and_assign_owner_locked()` once it knows the owner from the state word, and on `None` lets go of both and begins again. The three-argument park goes when nothing calls it.

**Reference**
`zircon/kernel/kernel/owned_wait_queue.cc`, `OwnedWaitQueue::BlockAndAssignOwner()`; `zircon/kernel/kernel/mutex.cc`, `Mutex::AcquireContendedMutex()`.

**Acceptance**
A test in which the `Mutex` slow path and an older walk run on two CPUs, with the lock the slow path waits for the one the walk holds, finishes, as `PiPark.AParkGivesWayToAnOlderWalk` does for the park with an owner.

## 4. A wake takes a waiter's edge back under the waiter's PI lock alone

**Severity**
Medium: not reached today, because only the tests park with an edge, and they take it back themselves before they wake the thread. It is unsynchronised writes to a queue's weight and its owners' the first time a thread parked with an edge is woken by a notify, a timeout or a suspend.

**Symptom**
Latent, cannot be triggered today. `WaitQueueBase::wake_dequeued_thread_locked()` calls `begin_propagate(thread, queue, REMOVE_SINGLE_EDGE_OP)` with the thread's PI lock held and the queue's lock already let go; a waiter with a record writes the queue's `m_ipv` and the owner chain's figures with none of their locks held. The debug build stops at the assertion "a queue is written under its own lock".

**Cause**
The notify takes the waiter off the queue under the queue's lock, lets it go, and takes the waiter's PI lock afterwards, because the PI lock is the outer one. The removal needs the queue and the chain after it held, with the waiter's PI lock before them, which is a chain transaction that can back off, and no wake is one yet. A hand-off also assigns the new owner, whose PI lock a release would take after the queue's, the opposite direction to a walk.

**Change**
The `Mutex` step: the removal holds the waiter's PI lock under a kept token, takes the queue with `acquire_in_chain()` and the chain after it with a walk from the queue, and begins again on back-off; the release's hand-off assigns the new owner in the same transaction. To be put to the user with the hand-off's lock order.

**Reference**
`zircon/kernel/kernel/owned_wait_queue.cc`, `OwnedWaitQueue::WakeThreadsLocked()` and `LockAndMakeWaiterListLocked()`: the woken threads' locks are taken under the queue's in one transaction before anything is written.

**Acceptance**
A thread parked with its edge and woken by a notify, by a timeout and by a suspend leaves every figure as the edges add up to, in the debug build with the assertion live, with no test taking the edge back first.

## 5. A thread that ends while it owns queues leaves them pointing at it

**Severity**
Medium: not reached today, because only the tests assign owners and they take them away first. A read of freed memory the first time an owner exits with a queue still owned.

**Symptom**
Latent, cannot be triggered today. `OwnedWaitQueue::disown_all_queues()` has no caller, so a thread that exits as the owner of a queue leaves the queue's `m_owner` pointing at its freed storage; the next owner change or park through that queue walks into it. Seen while writing `PiPark.AnOwnerThatWouldCloseALoopIsLeftOut`: a parker woken while it still owned a queue exited, and the next `assign_owner(nullptr)` on that queue trapped in `reset_owner()`. Nothing stops an exiting thread from being made an owner either.

**Cause**
The exit path was written before anything assigned owners. Zircon marks a thread that may no longer own queues and disowns them on exit, and the owner replacement refuses such a thread.

**Change**
Call `disown_all_queues()` from the exit path before the thread's storage can go, and add a flag, under the thread's PI lock, that `lock_for_owner_replacement()` checks to refuse an exiting thread. `disown_all_queues()` holds the PI lock and waits for each queue's lock, so it needs the treatment of item 3 before it can meet a walk.

**Reference**
`zircon/kernel/kernel/thread.cc`, `Thread::Current::Exit()`; `zircon/kernel/kernel/owned_wait_queue.cc`, `OwnedWaitQueue::DisownAllQueues()` and the `can_own_wait_queues_` check in `LockForOwnerReplacement()`.

**Acceptance**
A test in which a thread exits while it owns a queue with a waiter: the queue has no owner afterwards, the waiter's weight is where its edges say, and a later `assign_owner()` on the queue works.
