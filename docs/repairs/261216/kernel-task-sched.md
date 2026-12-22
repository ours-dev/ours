# kernel-task-sched outstanding repairs

## 1. Under round-robin, every wakeup sends the target CPU's running thread to the back of its queue

**Severity**
Medium: it is unfair, not wrong, and it happens today on every wakeup in the default build. A thread that runs while others keep waking threads onto its CPU gets less than its slice each time.

**Symptom**
Live in the default build (`sched_normal_discipline = "rr"`, `sched_unpark_preempt = true`, `kernel/kernel_params.gni`). Take a CPU whose running thread has most of its 64 ms slice left. A wakeup onto that CPU makes the running thread give up the CPU at once and go to the back of the FIFO, behind every thread already waiting, not only the woken one.

**Cause**
`Scheduler::unpark_thread()` asks the target CPU for a reschedule after every wakeup (`reschedule_mask(CpuMask::of(target_cpu))`), whatever the discipline says. The discipline is asked first (`Scheduler::unpark_preempt()` calls `unpark_preempt`), but its answer is thrown away. Every reschedule calls `put_prev_thread()` on the running thread after the pick (`Scheduler::evaluate_next_thread()`), and `RoundRobin::put_prev_thread()` puts that thread at the back of the FIFO, so under round-robin a reschedule is a rotation. A change of profile had the same defect until it began asking the discipline (`docs/changes/261216/kernel-task-sched.md`).

This depends on item 2 of `docs/repairs/260917/kernel-task-sched.md`: `Fair::unpark_preempt()` has its two thread arguments the wrong way round and answers Unimplemented. A wakeup that acts on the answer needs either a real answer from Fair first, or a rule for what Unimplemented means.

**Change**
Make the wakeup act on the discipline's answer, as a change of profile now does. Send the reschedule when the target CPU runs its idle thread, when the woken thread's discipline outranks the running one's, or when its discipline answers yes. Give `RoundRobin` an `unpark_preempt()` that answers no (a status other than `Status::Ok`), as it answers `profile_changed_preempt()`, so a woken thread waits for the running one's slice to end. Unimplemented is then Fair's answer alone: decide with the user between a reschedule, which item 2 shows to be a switch under Fair, and none.

**Reference**
Linux `wakeup_preempt_rt()`. A woken `SCHED_RR` task preempts the running one when its priority is higher. At equal priority it does so only to make room for a task that cannot run on another CPU (`check_preempt_equal_prio()`). Zircon `Scheduler::Unblock()` asks the target CPU for a reschedule on every wakeup, but its pick (`Scheduler::EvaluateNextThread()`) weighs the current thread and does not rotate it.

**Acceptance**
A ktest under round-robin wakes a thread onto a CPU whose running thread is mid-slice, and sees the running thread keep the CPU until its slice ends. `python3 .agents/skills/verify/scripts/boot_check.py --out out/pi` passes.

## 2. Fair's pick never weighs the running thread, so every reschedule under Fair is a switch

**Severity**
Medium: Fair is not the default discipline. Under it, every reschedule that finds an eligible waiter takes the CPU from the running thread, whatever their deadlines.

**Symptom**
Under `sched_normal_discipline = "fair"`, a reschedule switches to the first eligible thread that waits, even when the running thread is eligible and its virtual deadline is the earliest. A wakeup always sends a reschedule (item 1), so a wakeup onto a CPU preempts its running thread whenever some waiter there is eligible. When no waiter is eligible, the running thread runs on, until its request is spent or the first waiter is eligible. A reschedule asked for after a change of profile would switch out a lock's owner the moment priority inheritance boosted it. That is why a change of profile under a discipline with no answer sends none (`docs/changes/261216/kernel-task-sched.md`).

**Cause**
The scheduler picks before it puts the running thread back (`Scheduler::evaluate_next_thread()`: `pick_and_lock_next_thread()`, then `put_prev_thread()`). Fair's tree does not hold the running thread, because `Fair::set_next_object()` took it out and `Fair::enqueue_thread()` leaves it out. `Fair::evaluate_next_thread()` walks only the tree and returns its first eligible node. EEVDF picks, among the eligible entities including the running one, the one with the earliest virtual deadline. This pick leaves the running one out of that comparison.

**Change**
In `fair.cpp`, which is the user's: let `Fair::evaluate_next_thread()` keep `curr` when `curr` is still runnable here and eligible, and no eligible waiter has an earlier virtual deadline. Return the first eligible waiter only otherwise. The charge at the top of the function already brings `curr` up to date before the walk. Nothing has to change for the request of a `curr` that is kept: a pick does not restart it (since 2026-12-22, `docs/changes/261222/kernel-task-sched.md`). `Fair::slice_left()` has to: it takes a thread that goes on running to mean that no waiter is eligible, which this change makes false, and stops at the first eligible waiter, which is right only while that one is the next pick.

**Reference**
Linux `pick_eevdf()` (`kernel/sched/fair.c`) drops `curr` from the comparison only when it is not on the run queue or not eligible, and otherwise returns it when its deadline is the earliest. It also keeps `curr` in two cases this change need not copy: while its slice is protected (`RUN_TO_PARITY`), and when it is the only queued entity. Zircon `Scheduler::EvaluateNextThread()` keeps a current fair thread that has the earliest eligible finish time (`DequeueEarlierFairThread()`).

**Acceptance**
A ktest under Fair makes the running thread eligible with the earliest virtual deadline, wakes an eligible thread with a later one onto the same CPU, and sees the running thread keep the CPU. `python3 .agents/skills/verify/scripts/boot_check.py --out out/pi-fair --no-tests` passes.

## 3. Fair has no answer of its own to whether a change of profile reschedules

**Severity**
Medium: under Fair only, and a matter of latency, not of a wrong result. A ready thread made heavier, such as a lock owner boosted by priority inheritance on a CPU where another thread runs, waits until the next reschedule there: the end of the running thread's slice, a block or a wakeup.

**Symptom**
`PiResched.ADisciplineThatDoesNotAskGetsNoReschedule` logs `0 reschedules sent for 32 changes of profile` under Fair. No change of a Fair thread's profile reschedules its CPU.

**Cause**
`Scheduler::Pi::common()` asks the thread's discipline whether the change should reschedule (`profile_changed_preempt`, `kernel/include/ours/task/schedule.hpp`). A discipline without the method gets no reschedule (`docs/changes/261216/kernel-task-sched.md`). `Fair` has none, because `kernel/kernel/task/fair.cpp` is the user's to write. The answer is only worth giving once a reschedule under Fair weighs the running thread (item 2). Until then a yes switches to whichever waiter is eligible first, not necessarily the thread whose weight changed.

**Change**
Write `Fair::profile_changed_preempt(RunQueue &rq, Thread *curr, Thread *thread) -> bool` in `fair.cpp`. It is called under `rq`'s lock with `thread` already back in the queue at its new weight. Charge `curr` up to now first, then answer as the interface says (`schedule.hpp`), by the EEVDF pick made now over the queued threads and `curr`. When `thread` is not `curr`, answer true if the pick is `thread`. When `thread` is `curr`, answer true if the pick is not `curr`. A change that makes a third thread the pick, by moving the average every lag is measured from, gets no reschedule: it waits for the next one, as it does in Linux. Then give the test an expectation for Fair, keeping `sent == 0` for round-robin.

**Reference**
Linux `prio_changed_fair()`: a queued task is weighed by `wakeup_preempt()` → `wakeup_preempt_fair()`, which reschedules only when the pick (`pick_next_entity()`, `pick_eevdf()`) is that task itself. A running task whose priority fell gets `resched_curr()` without a pick. Here the running case asks the pick instead, which spares the reschedule when the running thread still wins. Zircon has no such question: `Scheduler::Pi::Common()` reschedules after every change of a runnable thread, and its pick weighs the current thread.

**Acceptance**
`SMP=4 python3 scripts/kshell_run.py --out out/pi-fair 'ktest sel=PiResched.*'` passes with its new Fair expectation, which matches what `Fair::profile_changed_preempt()` answers for the test's changes. `python3 .agents/skills/verify/scripts/boot_check.py --out out/pi-fair --no-tests` passes.

## 4. Fair re-places a thread placed again with a fresh request

**Severity**
Medium: under Fair only, which is not the default discipline. A thread loses or gains standing each time its profile changes, or a pick waits for its PI lock, and priority inheritance makes the first happen on every boost and every hand-off.

**Symptom**
Under `sched_normal_discipline = "fair"`, a waiting thread that `Scheduler::Pi::common()` or `Scheduler::pick_and_lock_next_thread()` takes out of its run queue and puts back (`DequeueOptions::Save`, then `EnqueueOptions::Restore`) comes back with a new virtual deadline, a whole slice from its new virtual time. Its lag is kept (since 2026-12-22, `docs/changes/261222/kernel-task-sched.md`). Its place in the tree can change though nothing about it should have, other than its weight.

**Cause**
`Fair::dequeue_thread()` and `Fair::enqueue_thread()` read neither `Save` nor `Restore`. The dequeue takes the thread's lag with the thread still counted in the weighted mean (`update_vlag()` before `dequeue_object()`). The enqueue places it against the mean without it (`adjust_vlag()` before `enqueue_object()`), corrected for its own weight (`placement_lag()`), and starts a fresh request (`Fair::start_request()`). That is right for a thread that slept and wakes, and not for one that never left. Round-robin had the same defect in its own terms and keeps the place now (`docs/changes/261217/kernel-task-sched.md`).

**Change**
In `fair.cpp`, which is the user's. On `Save`, keep the deadline relative to the virtual time beside the lag, which is kept already. On `Restore`, put the thread back at the same relative deadline, without a fresh request.

**Reference**
Linux `place_entity()` (`kernel/sched/fair.c`) scales the lag by the weight the entity adds to the mean. With `PLACE_REL_DEADLINE`, a dequeue that is not a sleep keeps the deadline relative to the virtual time (`dequeue_entity()`), and the enqueue restores it rather than granting a new slice.

**Acceptance**
A ktest under Fair changes the profile of a waiting thread without changing its weight and sees its virtual deadline, relative to its virtual time, and its lag unchanged. `python3 .agents/skills/verify/scripts/boot_check.py --out out/pi-fair --no-tests` passes.
