# kernel-sync changes

## Title: the count of spin locks held is read on the CPU the thread is on (T-0090) (2027-01-01)

**Files**
- `kernel/lib/gktl/include/gktl/counter.hpp`: `Counter::get()`
- `kernel/tests/chain_spin_lock_test.cpp`: `ChainSpinLock.AThreadThatHoldsNoneCountsNone`

**Symptom**
One of the runs of all kernel tests for T-0072 panicked with "a thread is woken under a spin lock with preemption on" (`WaitQueue::assert_may_notify()`), on a thread that held no lock.

**Cause**
`SpinLock::num_held_cpu()` reads the count with `gktl::Counter::get()`. That took the CPU's number, then the address of that CPU's slot, then the value. With preemption on, the thread can move to another CPU in between. It then reads the count of the CPU it left, where another thread may hold a lock. The assertion is the first reader with preemption on.

**Change**
`Counter::get()` is one load relative to `%gs`. Whoever holds a spin lock cannot be preempted, so at the moment of that load the count is the reader's own.

**Reference**
Linux: `this_cpu_read()`, against `per_cpu(var, smp_processor_id())`.

**Verification**
Before: with as many threads as CPUs, moved every millisecond 200 times, the test counted 9, 13 and 7 misreads in three runs. After: none in three runs, and none in the runs recorded for T-0072.

**Deliberately not done**
- `Counter::add()` and the others still find the slot first. They add atomically, so a move only books the event on the CPU the thread left.

**How it was found**
By the assertion, in a run of all kernel tests.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why is a count read in one instruction right, though the thread may move right after it?
2. Why does `add()` not need the same change?
3. Why would turning preemption off around the read hide what the assertion is for?
