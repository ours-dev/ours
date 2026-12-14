# kernel-sync outstanding repairs

## 1. A writer that takes an RwLock again and again starves its readers

**Severity**
Medium: a reader waits for milliseconds, with no wrong result. The address space lock is an `RwLock` that faults take shared and mapping changes take exclusive, so a thread that maps and unmaps in a loop can do this to the other threads of its process. That path has not been measured.

**Symptom**
On `perf/cow-rwlock`, `cowclone.bench mixed` at 4 CPUs: p99 of a fault is 9.6 ms while one CPU clones in the same tree, 22 us while it clones in another. With a counter in `acquire_shared_slowpath()`, readers that waited 3 ms or more had parked a median of 107 times, at most 501 (`docs/perf/261214/cow-lock-granularity.md`).

**Cause**
`release_wake_slowpath()` clears the waiter bits and wakes every reader, but the lock is free when it does. A woken reader has to run and win a compare-exchange; the writer that just released is already running, so its next `acquire()` takes the fast path first, and the reader parks again. `WRITER_WAITING` keeps readers from starving writers; nothing keeps a writer from starving readers, although the class comment calls the lock writer-fair.

**Change**
Give the readers the lock as they are woken: add their number to the reader count before unparking them, so that the next writer waits for them. A phase-fair ticket lock would also do it and changes more. Measure the wait first with a writer in a loop. Which to take is the user's call.

**Reference**
Linux `rwsem_mark_wake()` grants the read lock to the readers it wakes.

**Acceptance**
A test in which one thread takes and releases the lock exclusively in a loop sees another's shared acquire return within a few of those holds, and `mixed-private-fault-churn-same` on the tree lock branch has a p99 in microseconds.
