# kernel-sync outstanding repairs

## 1. A wake of an owned queue can tell one idle CPU for every thread it wakes

**Severity**
Low: a thread may wait behind another while a CPU is idle, until the periodic balance moves it. Read from the code, not observed.

**Symptom**
Latent, cannot be seen by a test today: it needs two or more woken threads each put behind another, with two or more CPUs idle that may run them.

**Cause**
`OwnedWaitQueue::wake_threads_locked()` wakes one thread at a time, and `Scheduler::unpark_thread(Thread *)` passes `do_unpark_thread()` an empty set of CPUs already told. The list form passes the set it has gathered, so that each thread wakes another idle CPU. With the requests of the wake held back, the repeats merge into one.

**Change**
Have the single form pass the CPUs already held back in the running thread's preemption state, or have the wake gather the set and pass it. Not the list form as it is: it takes each thread's PI lock, which the wake already holds.

**Reference**
None, this project's own design.

**Acceptance**
A test with two threads woken behind running ones and two idle CPUs sees both told.
