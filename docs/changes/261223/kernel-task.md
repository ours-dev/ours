# kernel-task changes

## A stopped Dpc worker is Dead before its CPU goes offline (2026-12-23)

**Files**
- `kernel/kernel/task/dpc.cpp`: `wait_until_dead()`, `DpcRunner::Queue::stop()`, `DpcRunner::stop_workers()`.
- `kernel/include/ours/dpc.hpp`: the contract of `stop_workers()`.

**Symptom**
`SchedStress.Mixed` found an offline CPU's run queue holding `Dpc/<cpu>/High`, sometimes `Dpc/<cpu>/Normal` too, in every run of the dbg image with 4 CPUs.

**Cause**
`stop()` answered once the worker had signalled that it left its loop. The worker had still to exit, and one preempted on the way stayed queued on the CPU that `take_cpu_offline()` then took away, though `stop_workers()` promises that none is left to run there.

**Change**
`stop()` also waits, within the same deadline, until the worker is Dead. `Thread::Current::exit()` turns preemption off before it sets Dead, so a Dead worker is never queued again.

The Normal worker is now stopped first. A worker that exits queues the Dpc that frees it on its CPU's Normal queue; with the Normal worker alive, the Low worker could be freed while `stop()` was reading its state. When the Normal worker does not leave in time the others are no longer asked to stop.

The price: a Low or High callback that waits for a Normal Dpc of the same CPU now times the stop out. No kernel code queues at Low or High.

Rejected: keeping preemption off from the worker's signal to its exit. No wait and no order would be needed, but `Thread::Current::exit()` requires preemption on, for the threads whose exit takes sleeping locks.

**Reference**
Linux's `kthread_park()` waits for the parked completion and then `wait_task_inactive()`, for the same gap between a thread saying it has stopped and it being off the run queue.

**Verification**
- Before the fix: the check failed in every run of the Fair and the default build.
- After: `ktest sel=SchedStress.*:Hotplug.*:Dpc.*` passed 10 runs of 10 in one boot of the Fair build; `ktest sel=all` there 199 passed, 0 failed, 18 skipped.
- `./ours test`: dbg and rel pass, 203 host tests, `ktest sel=all` 177 passed, 0 failed, 40 skipped.

**Deliberately not done**
`take_cpu_offline()` still leaves a CPU online with its workers stopped when `stop_workers()` times out, as before.

**How it was found**
By the invariant of `SchedStress.Mixed` that an offline CPU holds no thread, the first time it ran.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why is a signal from a thread not proof that it has left its CPU?
2. Why is Dead enough, though the thread is still running when it is set?
3. Why must the Normal worker stop first?
