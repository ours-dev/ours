# kernel-task-sched changes

## A change of profile asks the thread's discipline whether its CPU should reschedule (2026-12-16)

**Files**
- `kernel/include/ours/task/schedule.hpp` — a new optional method of a discipline, `profile_changed_preempt(rq, curr, thread) -> bool`, whose default is `false`
- `kernel/include/ours/task/rr.hpp`, `kernel/kernel/task/rr.cpp` — `RoundRobin::profile_changed_preempt()` answers `false`
- `kernel/kernel/task/scheduler_pi.cpp` — `Scheduler::on_thread_profile_changed()` asks the thread's discipline instead of comparing the weights. It ranks a thread of another discipline as a wakeup does, sends a CPU that runs its idle thread a reschedule without asking, and counts the reschedules it sends, per CPU
- `kernel/include/ours/task/scheduler.hpp` — `Scheduler::Current::num_profile_reschedules(cpu)`, the count, for the test
- `kernel/tests/pi_chain_test.cpp` — `PiResched.ADisciplineThatDoesNotAskGetsNoReschedule`
- `docs/repairs/261216/kernel-task-sched.md` — the wakeup that rotates under round-robin, Fair's pick that never weighs the running thread, and Fair's own answer, as outstanding items
- `.agents/skills/kernel-design/references/task.md` — the rule for when a change of weight reschedules

**Symptom**
Under round-robin, a change of a thread's weight could cut short the slice of the thread running on its CPU. Priority inheritance changes weights (a waiter's weight is lent to the owner of the `Mutex` it waits for, and taken back at the hand-off), and so does `Thread::override_base_profile()`. Round-robin reads no weight, so none of those changes should change who runs. But each one that made a ready thread heavier, or the running one lighter, sent the CPU a reschedule, and under round-robin a reschedule moves the running thread to the back of the queue. Nothing failed; the running thread lost the rest of its 64 ms slice. Under Fair the same rule sent reschedules whose effect it could not know.

**Cause**
The previous change (`66827cf5a`, `docs/changes/261216/kernel-sync.md`) made a change of weight ask for a reschedule. That was the user's decision 4 of that step, taken so that a boosted owner does not wait for its CPU's next tick. The condition was a detail of the implementation, not put to the user as a choice of its own:

```cpp
auto const may_preempt = state == Thread::State::Ready && new_weight > old_weight;
auto const may_be_preempted = state == Thread::State::Running && new_weight < old_weight;
if (may_preempt || may_be_preempted) {
    resched_cpu = which_cpu;
}
```

That is a rule about two things only a discipline knows: what a weight means to the order of its run queue, and what a reschedule does to the thread that runs. It is wrong for both of the disciplines this kernel has.

- **Round-robin reads no weight.** No change of profile moves a thread ahead of the running one, so the right answer is always no. A wrong yes is not a wasted pick, either. Every reschedule goes through `Scheduler::evaluate_next_thread()`, which calls `put_prev_thread()` on the running thread, and `RoundRobin::put_prev_thread()` puts that thread at the back of the FIFO. A reschedule under round-robin is a rotation.
- **Under Fair a reschedule is a switch, not a comparison.** The scheduler picks before it puts the running thread back (`Scheduler::evaluate_next_thread()`), and the running thread is not in Fair's tree, because `Fair::set_next_object()` took it out. So `Fair::evaluate_next_thread()` returns the first eligible thread that waits, in deadline order, and never compares the running one. Only when no waiter is eligible does the running thread run on, and then its slice and virtual deadline start again. Whether a heavier ready thread is the one picked is the discipline's arithmetic: EEVDF picks among the eligible threads (lag not negative) the one with the earliest virtual deadline, and a heavier thread may be neither. A change of any weight also moves the weighted average that every lag is measured from.

**Change**
The user chose, of two options, to ask the discipline, and then, once the review had shown what a reschedule does under Fair, that a discipline with no answer gets no reschedule (both 2026-12-16). `on_thread_profile_changed()` now ends, under the run queue lock and after the thread is back in its queue, with:

```cpp
auto *const curr = scheduler.m_run_queue.current_thread();
auto const theirs = curr->scheduler_state().discipline();
if (curr->is_idle_thread() || context.discipline() > theirs) {
    resched_cpu = which_cpu;
} else if (context.discipline() == theirs && context.schedule()->profile_changed_preempt(
                                                 scheduler.m_run_queue, curr, &thread)) {
    resched_cpu = which_cpu;
}
```

and the reschedule, sent once the lock is gone, is counted on the CPU it goes to.

- **The method.** `profile_changed_preempt(rq, curr, thread)` asks whether `thread` should now run before `curr`, or, when `thread` is `curr`, whether a thread that waits should now run before it. One method serves both, since `thread == curr` tells them apart.
- **The default is no reschedule.** A discipline that has not answered gets none, and no discipline in the tree answers yes yet. The change then takes effect at the CPU's next reschedule for another reason: the end of the slice, a block, a wakeup. A reschedule by default would have done worse than nothing under Fair. Take an owner O running on CPU 1, boosted because a heavier thread blocked on its mutex. A reschedule there hands CPU 1 to any eligible waiter, and O, still holding the lock, is switched out the moment it was boosted. Fair has no answer of its own yet (`fair.cpp` is the user's), so under Fair no change of profile reschedules. Stage 1 of `docs/perf/261215/priority-inversion.md` measured a boost with no reschedule, and it reached the ceiling: `l stretch` 1.18 and 1.43 against 1.17 and 1.59 for a holder that started boosted.
- **Round-robin answers never.** It says so itself rather than leaving it to the default, because it holds whatever the default is.
- **Two cases are not asked about.** A CPU running its idle thread always gets a reschedule, since there is nothing there to weigh against. A thread of another discipline than the running one is ranked by discipline, as `Scheduler::unpark_preempt()` ranks a woken one: the CPU reschedules if the thread's discipline outranks the running one's, and a new base profile may have moved it to another. The second case cannot arise today, as only Normal has a schedule. The first can, in a narrow window: the idle thread is itself Normal, and a thread can be queued on a CPU that has not yet switched away from its idle thread.
- **The count is of every reschedule sent, kept per CPU.** Whatever sends one (the discipline's yes, the idle CPU, a higher discipline), the test sees it on the CPU it was sent to.

Rejected:
- **Zircon's unconditional reschedule** (the other option for the method). It is right where a reschedule weighs the running thread against the waiters, and neither discipline here does that.
- **A reschedule by default** (the user's first choice, withdrawn on the review). It rested on a premise of mine that a reschedule the discipline did not need "costs a pick that keeps the running thread". Under this Fair that is false, as above.
- **The weight rule kept as the default.** It would put the reading of weights back in the shared layer, and under this Fair its reschedules still hand the CPU to whichever waiter is eligible first, not to the thread that got heavier.
- **Reusing `unpark_preempt` for the question.** Linux asks the same hook on a wakeup and on a change of priority. Here, though, the caller throws `unpark_preempt`'s answer away (`Scheduler::unpark_preempt()`), and Fair's version has its two thread arguments the wrong way round (`docs/repairs/260917/kernel-task-sched.md` item 2). A wakeup and a change of weight are also different events that a discipline may answer differently.

**Reference**
- Linux `prio_changed_fair()` (`kernel/sched/fair.c`). A running task whose priority fell gets `resched_curr()`; one whose priority rose does not. A queued one is weighed against the running one by the class, through `wakeup_preempt()` and `wakeup_preempt_fair()`, which asks `pick_next_entity()` and so `pick_eevdf()`. The class decides, as here.
- Zircon `Scheduler::Pi::Common()` (`zircon/kernel/kernel/scheduler_pi.cc`). It ends with `RescheduleMask(cpu_num_to_mask(state.curr_cpu_))` for every runnable target and lets the pick decide. Its pick, `Scheduler::EvaluateNextThread()`, keeps the current thread when it has the earliest eligible finish time, which this Fair's does not.

**Verification**
- Build: `out/pi` (round-robin) and `out/pi-fair` (Fair) build with no warning; clang-tidy reports nothing in the changed files.
- Test, round-robin: `SMP=4 python3 scripts/kshell_run.py --out out/pi 'ktest sel=PiResched.*:PiWake.*:MutexPi.*:PiPropagate.*:OverrideStress.*'` ran 10 and passed 10. `PiResched` logged `0 reschedules sent for 32 changes of profile`. It also checked that each spinner ran on CPU 1 and that its last change reached its weight, so the 0 is not a test that changed nothing.
- Test, Fair: the same on `out/pi-fair` ran 10 and passed 10, also with 0 of 32. Only a Fair build sees the default, since round-robin answers for itself; the default build sees the caller's rules and round-robin's answer.
- Mutations, each restored byte for byte:
  - the old weight rule put back for a ready thread made `PiResched` fail under round-robin, with 8 reschedules sent;
  - the default set to `true` made it fail under Fair, with 32 sent;
  - `RoundRobin::profile_changed_preempt()` answering `true` made it fail under round-robin (run on the first form of the test, which counted only the discipline's yes).
- `boot_check`: see the commit's verification, run before it.
- Review: an adversarial review of the first form of this change found ten problems. Nine were confirmed; one is real but cannot be reached today. Fixed here: the default, the cross-discipline rule, the count, the test's failure paths, and the claims and references in these documents. Recorded in the repair file: Fair's pick and Fair's answer. Left to the next change: the round-robin FIFO place. A re-check found all ten dealt with and raised ten smaller points. Each is fixed here: the contract's two exceptions, the test's positive checks, Fair's spec made one rule, the references' departures from Linux, and the attribution of the rules to the user.
- Not measured: what the change does to `inversion.bench`. Step 7 of the priority inheritance work (`docs/perf/261215/priority-inversion.md`) measures the tree with this change in it.

**Deliberately not done**
- **Fair's half.** `Fair::evaluate_next_thread()` never weighs the running thread, and `Fair::profile_changed_preempt()` is not written. Both are in `fair.cpp`, which is the user's, and they are items 2 and 3 of `docs/repairs/261216/kernel-task-sched.md`.
- **The wakeup path.** `Scheduler::unpark_thread()` still sends the target CPU a reschedule after every wakeup, so under round-robin a wakeup still rotates the running thread. That was so before this change and is item 1 there.
- **The FIFO place of a re-placed thread under round-robin.** Two places take a ready thread out of its queue and put it back (`Save`, then `Restore`): `on_thread_profile_changed()`, and `Scheduler::pick_and_lock_next_thread()` when it lets go of the run queue lock to wait for the picked thread's PI lock. `RoundRobin::enqueue_thread()` puts every thread at the back, so a boost sends a ready owner behind every thread that waits, and a pick that had to wait sends the thread it picked there. It is live in the default build, and the next change fixes it, with the user's approval of 2026-12-16.
- **The comment in `OwnedWaitQueue::override_thread_base_profile()`** still says the scheduler hook "asks for that reschedule", where now it asks only when the discipline says so. That file holds another session's uncommitted work, and a commit of it would take that work too.
- **A test that times the slice.** The test counts the reschedules sent to the spinners' CPU, which is what decides whether a slice is cut. Timing a slice under an emulator was not worth the flakiness.

**How it was found**
The user read `on_thread_profile_changed()` and asked why it decided by the weight alone whether a thread may preempt. Reading how a reschedule goes under each discipline answered that. Every reschedule calls `put_prev_thread()` after the pick (`Scheduler::evaluate_next_thread()`), and round-robin's `put_prev_thread()` puts the running thread at the back. Zircon's `Scheduler::Pi::Common()` and Linux's `prio_changed_fair()` showed the two other ways to do it. The review then read `Fair::evaluate_next_thread()` and `Fair::set_next_object()` and found that a reschedule under Fair never weighs the running thread, which overturned the default first chosen.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why is a reschedule that nothing needed a lost slice under round-robin, and a switch to another thread under this Fair, rather than a pick that keeps the running thread?
- Why would a reschedule by default switch a lock's owner out at the moment priority inheritance boosted it?
- What would Fair's pick have to do for a reschedule to be harmless, and which two functions show it?
