# kernel-sync outstanding repairs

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

## 3. A thread that ends while it owns queues leaves them pointing at it

**Severity**
Medium: a read of freed memory the first time a thread exits while it owns a queue. A mutex's owner releases it before it exits, as every caller does, and the queue's owner goes with the release; the tests take the owners they assign away first. A thread that exits holding a mutex does reach it.

**Symptom**
Reached only by a thread that exits holding a mutex another thread waits for, which no caller in the tree does. `OwnedWaitQueue::disown_all_queues()` has no caller, so a thread that exits as the owner of a queue leaves the queue's `m_owner` pointing at its freed storage; the next owner change or park through that queue walks into it. Seen while writing `PiPark.AnOwnerThatWouldCloseALoopIsLeftOut`: a parker woken while it still owned a queue exited, and the next `assign_owner(nullptr)` on that queue trapped in `reset_owner()`. Nothing stops an exiting thread from being made an owner either.

**Cause**
The exit path was written before anything assigned owners. Zircon marks a thread that may no longer own queues and disowns them on exit, and the owner replacement refuses such a thread.

**Change**
Call `disown_all_queues()` from the exit path before the thread's storage can go, and add a flag, under the thread's PI lock, that `lock_for_owner_replacement()` checks to refuse an exiting thread. `disown_all_queues()` holds the PI lock and waits for each queue's lock with a Guard, which never gives way: an older walk that holds the queue and waits for that PI lock deadlocks with it. It has to take its locks as a transaction, as the parks and the wakes do since the entry of 2026-12-16 ("A mutex lends its waiters' weight..."), before it has a caller.

**Reference**
`zircon/kernel/kernel/thread.cc`, `Thread::Current::Exit()`; `zircon/kernel/kernel/owned_wait_queue.cc`, `OwnedWaitQueue::DisownAllQueues()` and the `can_own_wait_queues_` check in `LockForOwnerReplacement()`.

**Acceptance**
A test in which a thread exits while it owns a queue with a waiter: the queue has no owner afterwards, the waiter's weight is where its edges say, and a later `assign_owner()` on the queue works.
