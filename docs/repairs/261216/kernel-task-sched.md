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
Make the wakeup act on the discipline's answer, as a change of profile now does. Send the reschedule when the target CPU runs its idle thread, when the woken thread's discipline outranks the running one's, or when its discipline answers yes. Give `RoundRobin` an `unpark_preempt()` that answers no (a status other than `Status::Ok`), as it answers `profile_changed_preempt()`, so a woken thread waits for the running one's slice to end. Unimplemented is then Fair's answer alone: decide with the user between a reschedule, whose pick weighs the running thread since 2026-12-22 (`docs/changes/261222/kernel-task-sched.md`), and none.

**Reference**
Linux `wakeup_preempt_rt()`. A woken `SCHED_RR` task preempts the running one when its priority is higher. At equal priority it does so only to make room for a task that cannot run on another CPU (`check_preempt_equal_prio()`). Zircon `Scheduler::Unblock()` asks the target CPU for a reschedule on every wakeup, but its pick (`Scheduler::EvaluateNextThread()`) weighs the current thread and does not rotate it.

**Acceptance**
A ktest under round-robin wakes a thread onto a CPU whose running thread is mid-slice, and sees the running thread keep the CPU until its slice ends. `python3 .agents/skills/verify/scripts/boot_check.py --out out/pi` passes.
