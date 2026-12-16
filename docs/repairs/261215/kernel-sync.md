# kernel-sync outstanding repairs

## 1. `concurrent::ChainLock::acquire_first_in_chain()` traps when the holder is older

**Severity**
Medium: not reached today (nothing calls it), and a certain trap the first time a walk's first lock is taken while another transaction holds it.

**Symptom**
Latent, cannot be triggered today. It fires the first time a transaction takes the first lock of its walk and finds it held, which is any contended lock: the token it draws is younger than every token already issued, so `try_acquire()` answers `Backoff`, and `acquire_first_in_chain()` requires `Retry` (`detail::require(result == Result::Retry)`), so it traps in the release kernel too. The unit test does not meet it because its lock is never held when it is taken.

**Cause**
The comment says back-off is impossible with nothing held, and the code takes that to mean the answer cannot be `Backoff`. It can: what is impossible is *backing off*, which has nothing to release, so the right answer to `Backoff` there is to wait. Zircon's `AcquireFirstInChain()` spins on both and asserts only against a cycle.

**Change**
Spin on `Retry` and on `Backoff`, trap on `Cycle`; add a test that takes the first lock of a walk while it is held under an older token. The library is the submodule `system/lib/concurrent`, so it is a commit there and a bump of the gitlink here. `ChainSpinLock::acquire()` does not call it for this reason.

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

## 3. The slow paths that hold the running thread's PI lock and wait for an owned queue's lock cannot give way to an older walk

**Severity**
Medium: not reached today, because nothing but the `PiChain` tests walks a chain, and the owned queue has no owner assigned on the `Mutex` path yet. It becomes a deadlock the moment the walk is wired into them.

**Symptom**
Latent, cannot be triggered today. `Mutex::acquire_slowpath()` and `OwnedWaitQueue::park_and_assign_owner()` hold the running thread's PI lock and then take the queue's lock with a Guard, which waits. Once they walk the chain from there, one of them can hold the queue and wait for a lock further down while an older walk holds that lock and waits for the PI lock they hold. The wake paths of a parked thread (`handle_timeout()` and `suspend_or_kill()`) were made to give way in the entry of 2026-12-15, "A wake aimed at one parked thread gives way to an older walk"; these two were left because their shape is not known until the walk is called from them.

A plain `WaitQueue` (`Event`, `Semaphore`, `RwLock`) is not affected: every chain ends at it, so a walk holding its lock waits for nothing after it.

**Cause**
The site takes the second lock with a plain `acquire()`, which draws a token younger than any holder and waits, never giving up the first. A walk gives way only to an older holder, and the site is the younger one that never does. Zircon has no such site because every acquisition of a second lock is a chain-lock transaction that can back off.

**Change**
Decide when the walk is wired into the `Mutex` slow path. The wake paths took a try on the inner lock and a retry from the top (option B of the user's choice of 2026-12-15); these two hold the lock across a reschedule, so a retry has to give the PI lock back before the thread parks, and the other option, a token kept by the site that takes both locks with `acquire_in_chain()` and begins again under it on `Backoff`, may suit them better. The `Mutex` step puts that choice to the user.

**Reference**
`zircon/kernel/kernel/owned_wait_queue.cc`, `OwnedWaitQueue::BlockAndAssignOwner()`: the queue's lock first with `AcquireFirstInChain()`, then the thread's lock with a retry loop around the whole.

**Acceptance**
A test in which the `Mutex` slow path and an older walk run on two CPUs, with the lock the slow path waits for the one the walk holds, finishes.


## 4. The chain walk reads a thread's blocking queue under the thread's lock, and a notify clears it under the queue's

**Severity**
Medium: not reached today, because only the tests and `override_thread_base_profile()` for a waiter that has added its weight (none does yet) walk a chain. It is a race the first time a walk starts at a thread while a notify wakes it.

**Symptom**
Latent, cannot be triggered today. `lock_pi_chain_common()` takes the queue a thread is blocked on from `waiter_state().wait_queue()` under the thread's PI lock, and then locks that queue. A notify takes the waiter off the queue (`dequeue_front_locked()`) under the queue's lock alone and clears the pointer there, and takes the woken thread's PI lock only afterwards. A walk that read the pointer before the notify and locks the queue after it holds a queue the thread is no longer in, and writes weight into it.

**Cause**
The pointer is guarded by two locks that no one holds together: the queue's for the dequeue, the thread's for the park. `override_thread_base_profile()` re-reads it once the queue is held and gives up if it changed; the walk itself does not.

**Change**
Decide with the park and wake paths (the two-phase park API): either the wake takes the thread's PI lock before it dequeues, which is the order of the walk, or the walk re-reads the pointer once the queue is held and treats a mismatch as the end of the chain. The first also fixes where an edge is removed; it changes the order `Mutex::release_slowpath()` publishes the new owner in.

**Reference**
Zircon's `Thread::blocking_wait_queue_` is guarded by the thread's lock, and an unblock takes it before it takes the queue off.

**Acceptance**
A test in which a walk from a parked thread and a notify of its queue run on two CPUs, many rounds, finishes and leaves every weight as the edges add up to.

## 5. A walk's caller cannot tell a loop that closes on its own lock from one that closes on the walk's

**Severity**
Low: the callers are tests.

**Symptom**
`lock_pi_chain_common<StopAtCycle>()` reports the node the chain came back to. When it is a lock the caller took first (the queue an owner edge starts at), `unlock_pi_chain_common(start, nullptr)` would release it and the caller would release it again; when it is a lock the walk took, passing it as the stop point leaves it held for ever. The tests pass the node as the stop point only when it is the caller's own, which the caller has to know.

**Cause**
`PiChainLock` names the node and not whose it is.

**Change**
Say it in the result, or have `unlock_pi_chain_common()` stop at any lock the caller holds under the token, as it already stops at `start`. Decide with the two-phase park API, the first real caller.

**Reference**
None.

**Acceptance**
The test helper that adds an owner edge no longer needs to compare the node with the queue.
