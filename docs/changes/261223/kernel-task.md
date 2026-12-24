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

## A wake does not land on a CPU that has gone offline (2026-12-23)

**Files**
- `kernel/kernel/task/scheduler.cpp`: `Scheduler::accepts()`, `Scheduler::place_woken()`, `with_target_scheduler()`, both `unpark_thread()`, `do_unpark_thread()`.
- `kernel/include/ours/task/scheduler.hpp`: declares `accepts()` and `place_woken()`; `do_unpark_thread()` requires the run queue lock.

**Symptom**
`SchedStress.Mixed`, with priority changes added, found a Ready worker free to run anywhere queued on an offline CPU, in about 1 run of 8 on 4 CPUs, Fair and default builds alike.

**Cause**
`unpark_thread()` chose a CPU from the Active mask without a lock, and `do_unpark_thread()` queued the thread there without looking again. A CPU that `deactivate()` cleared and drained in between kept the thread. `deactivate()` and stealing already placed through a check under the target's lock; the wake did not.

**Change**
A wake places through `with_target_scheduler()`, which chooses again when the target does not accept the thread:

```cpp
// before
target_cpu = select_target_cpu(thread);
Current::get(target_cpu).do_unpark_thread(thread, options);   // locks, never looks at Active
// after
with_target_scheduler<select_target_cpu>(thread, ...);        // lock, accepts(), queue
```

What a CPU accepts is now one rule, `accepts()`: it is Active, or the thread has no Active CPU to go to. The second half is what lets a thread kept to an inactive CPU, and every thread at boot, be placed at all; the old gate would have looped for ever on them. It is the rule `deactivate()` already leaves threads queued by.

`UnparkOptions::ThisCpu`, which nothing passes, is a preference: the running CPU is taken only if it accepts the thread.

Rejected: waiting in `deactivate()` for wakes under way, as Linux does with an RCU grace period. A second mechanism beside the gate the other two placements already use.

**Reference**
Linux closes the same gap the other way: `sched_cpu_deactivate()` clears the active bit and then calls `synchronize_rcu()`, so a wake that chose the CPU has placed its thread before the CPU is drained.

**Verification**
- With 20000 turns of an empty loop between the choice and the lock: before, 5 runs of 6 failed; after, 12 of 12 passed.
- `SchedStress.Mixed`: 200 runs in a row pass on the Fair build and 50 on the default one. Run 241 on Fair panicked on the defect of the next entry.
- `./ours test`: dbg and rel pass, 203 host tests, `ktest sel=all` 177 passed, 0 failed, 40 skipped.
- `ktest sel=all` on the Fair build fails some timing tests in some runs, `Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity` among them, with and without this change (9 runs of each, taken in turn).

**Deliberately not done**
A thread kept to a CPU that has left the online mask still fails the assertion in `select_target_cpu()` when woken, as before.

**How it was found**
By `SchedStress.Mixed`; a temporary count of wakes that landed on an inactive CPU named the stranded thread in every failing run.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why is a check of the Active mask without the target's lock not enough?
2. Why must an inactive CPU accept some threads?
3. Why can the retry loop not go round for ever?

## A priority change waits for a move to end, however it is timed (2026-12-23)

**Files**
- `kernel/include/ours/task/scheduler_state.hpp`: `SchedulerState::is_settled_on()`; the transient state and the CPU number are atomics.
- `kernel/kernel/task/scheduler_pi.cpp`: `Scheduler::Pi::common()` asks `is_settled_on()`.
- `kernel/kernel/task/scheduler.cpp`: the writes of the CPU number; the comment on `steal_work_from()`.
- `docs/repairs/261103/kernel-task-sched.md`: item 26 removed.

**Symptom**
`Assertion failed on ctx.curr_cpu() == m_run_queue.m_which_cpu`, once in 241 runs of `SchedStress.Mixed` on the Fair build.

**Cause**
`Pi::common()`, holding the run queue lock of the CPU the thread named, read the CPU and then whether the thread was migrating. A move by `deactivate()` or stealing that ended between the two left it with the old CPU and a thread no longer Migrating. That the panic seen came this way is inferred: its log has no backtrace, and widening the gap between the two reads gives the same assertion in the first run.

**Change**
The state is read first, then the CPU:

```cpp
// before
if (context.curr_cpu() != which_cpu || rqs.is_transient_state_migrating()) { /* try again */ }
// after
return !m_runqueue_state.is_transient_state_migrating() && curr_cpu() == cpu;
```

An arrival writes the CPU under the new run queue lock and releases the state after it, so a state read as no longer Migrating carries the new CPU with it. A departure is written under the lock the reader holds, so none starts meanwhile.

Rejected: every move of a queued thread holding its PI lock. `deactivate()` and stealing hold a run queue lock, inside which the PI lock can only be tried, so both would need a way back.

**Reference**
Linux's `__task_rq_lock()` asks the same two questions under the run queue lock; there the new CPU is written while the old lock is still held, which a move whose destination is chosen later cannot do.

**Verification**
- With 20000 turns of an empty loop between the two reads: before, the first run panicked; after, 12 of 12 passed.
- `SchedStress.Mixed`: 500 runs in a row pass on the Fair build and 100 on the default one.
- `ktest sel=all`: 3 runs of 3 pass on the Fair build.
- `./ours test`: dbg and rel pass, 203 host tests. Of 8 runs of `ktest sel=all` on the default build, one failed `Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity`, a test that changes no priority.

**Deliberately not done**
The comment on the CPU number in `SchedulerState`'s constructor, about zero standing for no CPU, is as it was.

**How it was found**
By `SchedStress.Mixed`, in a long run of repeats.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does the run queue lock not keep a move from ending while it is held?
2. Why can no move start while it is held?
3. Why does reading the state first fix what reading it second did not?

## A directed yield takes only a thread queued on this CPU (2026-12-23)

**Files**
- `kernel/kernel/task/scheduler.cpp`: `yield_to_thread()`, `dequeue_thread()`.
- `kernel/kernel/task/fair.cpp`, `rr.cpp`: their own queue-state tests are gone.
- `kernel/include/ours/task/thread.hpp`: what `yield_to()` answers.
- `kernel/tests/yield_to_test.cpp`: new.

**Symptom**
`Thread::Current::yield_to()` naming a thread of another CPU panicked the kernel with a page fault. Nothing in the kernel called it.

**Cause**
The disciplines accepted any thread whose queue state was active, which is true of one queued or running on any CPU, and the pick switched to the nominated thread without asking where it was.

**Change**
The named thread is accepted only if it is settled on this CPU, queued and ready, read under its PI lock, which is tried and not waited for because the run queue lock is held. That lock joins the chain lock transaction of the caller's PI lock, restarted for it and finalized again, as a reschedule does for the thread it switches to. The caller itself is refused. A nomination is cleared when its thread leaves the queue other than for a moment (`DequeueOptions::Save`), so what the pick takes is queued here. Stealing already passed a nominated thread over.

Rejected: checking again at the pick. A thread gone elsewhere would have to be told from one still here without its PI lock.

**Reference**
Linux `yield_to()` locks both run queues and checks the target is still on the one it read.

**Verification**
- `YieldTo.RunsOnlyAThreadQueuedHere`: panics before, passes after, on the Fair and the default build.
- `SchedStress.Mixed` names a peer in half its yields.

**Deliberately not done**
No yield to a thread of another CPU: it would have to be moved here, which nothing asks for.

**How it was found**
Reading the call while adding yields to `SchedStress.Mixed`.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why is the queue state alone not enough to tell that a thread is queued here?
2. Why is the PI lock tried rather than waited for?
3. What takes a nominated thread off the queue between the call and the pick?

## `Thread::detach_and_resume()` is gone (2026-12-23)

**Files**
`kernel/include/ours/task/thread.hpp`; the comments in the kernel tests that explained the two calls.

**Symptom**
A call did not link.

**Cause**
Declared and never defined.

**Change**
The declaration is deleted, as the user chose over defining it. `detach()` then `resume()` does it.

**Reference**
None, this project's own design.

**Verification**
`grep -rn detach_and_resume kernel` finds nothing, and the images build.

**Deliberately not done**
None.

**How it was found**
Writing `SchedStress.Mixed`, which did not link.

**The user's prediction**
None.

**Three questions you should be able to answer**
None.
