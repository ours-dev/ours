# kernel-task-sched changes

## Profile::recompute_effective_profile() defines the effective weight as the base weight plus the inherited weight (2026-12-15)

**Files**
- `kernel/include/ours/task/scheduler_profiles.hpp` — `Profile::recompute_effective_profile()` defined, with a compile-time check of what it computes

**Symptom**
Latent, cannot be triggered today: the function was declared and defined nowhere, and `InheritedProfile::inherited_weight` was written by nothing and read by nothing, so a thread could not run at any weight but its own. `Scheduler::Pi::common()` calls the function, but that is a template nothing instantiates, which is why the missing definition never reached the linker. It would the day something called it.

**Cause**
Priority inheritance has three hops after the lock protocol: the weights waiting behind a thread are summed into its `InheritedProfile`, the effective profile is recomputed from the base and the inherited one, and the scheduler re-places the thread, which a queued thread's position in a run queue requires, since it depends on its weight. The middle hop was the one that had a name and no body.

**Change**
The weights add:

```cpp
constexpr auto recompute_effective_profile() -> void {
    effective.weight = base.weight + inherited.inherited_weight;
    effective.discipline = base.discipline;
}
```

A thread that owns a lock others wait for has to get the CPU time they would have got as well as its own. With the maximum instead, a holder with two waiters of the same weight w would run at w, as it would with one, while the two take 2w of the CPU between them if they run. `inherited_weight` is therefore the total of what waits behind the thread, and the largest of it is not what the field means.

It is `constexpr` and a `static_assert` beside it proves it: with nothing inherited the effective weight is the base weight, with a waiter of the highest priority it is the two together, and with the waiter gone it is back to the base weight. Nothing calls it at run time yet.

**Reference**
Zircon `SchedulerState::RecomputeEffectiveProfile()` (`zircon/kernel/kernel/scheduler_state.cc`): for a fair thread `ep.SetFair(bp.fair.weight + ipv.total_weight)`. The deadline branches are not taken here, since Deadline is not implemented.

**Verification**
`boot_check.py --out out/pi`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 7/7 required), host tests 186 passed, ktest 107 passed, 17 skipped; the Fair build (`out/pi-fair`) boots both images. The assertion is checked by every build that includes the header. Not measured: it changes no behaviour, nothing calls it.

**Deliberately not done**
`EffectiveProfile::notify_base_profile_overrided()` is still empty, `Scheduler::on_thread_base_profile_overrided()` is still empty and `Scheduler::Pi::common()` is still a skeleton nothing calls, so the effective weight does not reach a run queue. That is the next hop, and it is scheduler machinery, not this file. `Fair::override_thread_base_profile()` calls `notify_base_profile_overrided()`, which cannot recompute, since it holds neither the base nor the inherited profile, and Fair is the user's file; where the recomputation goes is for the user to decide.

**How it was found**
`docs/perf/261215/priority-inversion.md`: reading the path from `Thread::override_base_profile()` to a run queue to see what a priority-inheritance stage would have to change.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why is the inherited weight the total of the waiters' weights and not the largest one?
- Why does a thread have to leave its run queue before its effective weight changes, and come back after?
- Why did a missing definition of a function that `Scheduler::Pi::common()` calls not stop the kernel from linking?

## Scheduler::on_thread_base_profile_overrided() puts a thread back in its run queue at its new weight (2026-12-15)

**Files**
- `kernel/kernel/task/scheduler_pi.cpp` — `Scheduler::on_thread_base_profile_overrided()` written: dequeue, `recompute_effective_profile()`, enqueue, under the run queue lock of the thread's CPU
- `kernel/kernel/task/owned_wait_queue.cpp` — `OwnedWaitQueue::override_thread_base_profile()` no longer calls the empty `notify_base_profile_overrided()` before the hook; its comment says what the hook does and does not yet
- `kernel/kernel/task/rr.cpp` — `RoundRobin::enqueue_thread()` of the running thread marks it active again

**Symptom**
`Thread::override_base_profile()` stored the new base profile and did nothing else: the thread's effective weight, the weight its run queue had counted for it and, under Fair, its virtual deadline stayed what they were. Measured with `inversion.bench` (`docs/perf/261215/priority-inversion.md`): a holder raised to the high thread's priority in the middle of its critical section was outweighed by the medium thread as before. The hook that was to reweight it, `Scheduler::on_thread_base_profile_overrided()`, was an empty function.

**Cause**
Three hops lay between a changed weight and the run queue, and none had a body: `EffectiveProfile::notify_base_profile_overrided()` is empty and cannot recompute, since it holds neither the base nor the inherited profile; the scheduler hook was empty; and `Scheduler::Pi::common()`, which does the dequeue and enqueue, is a template nothing instantiates. A queued thread's place in its run queue, and the queue's total weight, depend on its weight, so the weight cannot be changed under it.

**Change**
The hook does the sequence `Pi::common()` was written for, without the wait queue and propagation that come with the lock protocol:

```cpp
dequeue_thread(&thread, Save | SkipClock);
profile.recompute_effective_profile();
enqueue_thread(&thread, Restore | SkipClock);
```

- The thread is taken by the CPU it names, `curr_cpu()`, under that CPU's run queue lock, which nests inside the PI lock the caller holds: the order `on_thread_init()` and the unpark path already take them in.
- The running thread goes through the same pair. A discipline holds the running thread off its queue and the scheduler counts it, so the pair re-places it and fixes the count without a queue to leave.
- A thread that is neither Ready nor Running (parked, asleep, not started) only has its profile recomputed: its weight is read when it is enqueued, which is when it wakes.
- A thread in the Migrating window is on no queue and still names the CPU it left, so dequeuing it would take it out of a queue it is not in and leave the queue's count and weight one thread short. The hook drops the lock, spins once and reads where the thread is again. This is the defect item 26 of `docs/repairs/261103/kernel-task-sched.md` describes for `Pi::common()`; the item stays, since `Pi::common()` is still the skeleton.
- `RoundRobin::enqueue_thread()` of the running thread was a plain return. `RoundRobin::dequeue_thread()` of it records "no longer active" (`on_dequeue()`), so after the pair the running thread stayed inactive, and `put_prev_thread()`, which re-queues a thread only if it is active, dropped it at the next switch. Measured, with the rest of this change and without this line: `inversion.bench` on the round-robin build hangs at its first `1-medium-boost-mid` case, the holder never running again (no prompt within 120 s). The line makes the enqueue say "active" again.
- `notify_base_profile_overrided()` is not called any more, and stays declared and empty: the recomputation it was meant to start is done by the hook, where the base and the inherited profile are both at hand.

The reschedule a boosted thread may call for (it can now outrank the running one) is not asked for: a boosted thread waits for its CPU's next pick, as the comment in `override_thread_base_profile()` says. Fair's `unpark_preempt()` is unimplemented as well, so a thread woken at a higher weight waits the same way.

**Reference**
Zircon `Scheduler::ThreadBaseProfileChanged()` (`zircon/kernel/kernel/scheduler_pi.cc`) calls `Pi::Common()`, which takes a thread off its scheduler's queues, recomputes its effective profile and puts it back, under the scheduler's queue lock. Zircon takes the thread's chain lock first and the queue lock second; this tree's PI lock is a plain spin lock taken in the same order.

**Verification**
`boot_check.py --out out/pi`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 7/7 required), host tests 186 passed, ktest 107 passed, 17 skipped; `--out out/pi-fair --no-tests`: both images PASS. `inversion.bench` `1-medium-boost-mid` and `2-medium-boost-mid`, three boots of each build (`docs/perf/261215/priority-inversion.md`, Stage 1): under Fair `l stretch` is 1.18 and 1.43 against 5.37 and 10.6 for the same boots' cases without the raise, and as low as the `boosted` cases that start the holder at the high priority; under round-robin, which reads no weight, they are within 0.3 percent of the cases without it. Failures: of the first six stage boots, three failed (the Fair build twice, the round-robin build once) while the host's load average was 8 to 11 from other work, and only the round-robin one kept its log: `a thread did not join` in round 2, with the guest clock at 1996 s in round 1, where a boot gets to round 1 at about 13 s, and a gap of 988 s inside the case that failed. A host that stops the emulator for minutes explains both, a lost thread explains neither the clock nor the gap, but that is not shown. 24 later boots of the same code (12 of each build: 4 on a quiet host, 8 with the host's load at about 7, 12 of them the two stage collections) ran without a failure. The failed boots' samples are not in the stage's files.

**Deliberately not done**
- The lock protocol (`lock_for_owner_replacement()`, `lock_pi_chain_common()` and the rest of `owned_wait_queue.cpp`'s stubs) and the walk through `Pi::common()`: a Mutex still does not give its holder the waiters' weight. The hook is what that walk will call for each thread it changes.
- A reschedule for a thread whose new weight outranks the running one.
- Fair itself: nothing in `fair.cpp` or `fair.hpp` changed. `Fair::override_thread_base_profile()` there still calls the empty `notify_base_profile_overrided()` and nothing reaches it; the generic hook does its job from outside, which is what lets Fair stay as it is.
- A stress test of the hook racing `steal_work_from()`: the Migrating branch is read off the code and was not run.

**How it was found**
`docs/perf/261215/priority-inversion.md`: reading the path from `Thread::override_base_profile()` to a run queue to see what a priority-inheritance stage has to change, after `Profile::recompute_effective_profile()` was defined.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why does the running thread go through `dequeue_thread()` and `enqueue_thread()` too, when it is on no queue?
- Why must the hook not dequeue a thread that is Migrating, and why does it wait instead of skipping it?
- Why did round-robin lose the running thread after the pair, and which of the two disciplines' dequeues records what?

## A reschedule no longer waits for the next thread's PI lock with the run queue lock held (2026-12-15)

**Files**
- `kernel/kernel/task/scheduler.cpp` — `Scheduler::pick_and_lock_next_thread()` written, called by `evaluate_next_thread()`; `switch_context()` no longer takes the PI lock of the thread it switches to, and asserts that it is held
- `kernel/include/ours/task/scheduler.hpp` — the declaration, and the comments of `evaluate_next_thread()` and `switch_context()` say where the lock is taken now
- `kernel/kernel/task/scheduler_pi.cpp` — `on_thread_base_profile_overrided()` only records the new weight of a thread that is Ready and not in a queue
- `kernel/tests/override_stress.cpp`, `kernel/tests/BUILD.gn` — `OverrideStress.NoDeadlockWhileTheTargetsSwitch`, which reproduces the hang
- `docs/repairs/261007/kernel-smp.md` — a sentence in item 1 that said this order "will matter once they are filled in" now says it did

**Symptom**
Changing the base profile of a thread that another CPU is about to switch to hangs both CPUs, with interrupts off. The test starts two threads on one CPU that call `yield()` in a loop, so each reschedule picks the other one, and has a thread on a second CPU call `override_base_profile()` on them in turn. Before this change it stopped within 0 to 210 of 50000 changes in 10 boots of 10 (5 of each discipline), and the lockup report of the NMI that `kshell_run.py` sends after 15 s of silence showed the two CPUs:

```text
cpu1 override-stress/driver  SpinLock::acquire <- Scheduler::on_thread_base_profile_overrided <- OwnedWaitQueue::override_thread_base_profile  (1 spin lock held: the target's PI lock)
cpu2 override-stress/yield   SpinLock::acquire <- Scheduler::reschedule_common <- Thread::Current::yield                                       (2 spin locks held: its own PI lock and its run queue lock)
```

The frames are read off the addresses of the report with `llvm-nm` on the debug kernel; `switch_context()` is inlined into `reschedule_common()`. Which lock each is waiting for is read off the code, not off the report.

**Cause**
Two paths took the same two locks in opposite orders. `on_thread_base_profile_overrided()` is called with the thread's PI lock held and takes the run queue lock of the thread's CPU, to put the thread back in the queue at its new weight. That is the order of every path that changes a thread (`on_thread_init()`, the unpark, the affinity change): a PI lock outside, a run queue lock inside. `switch_context()` held the run queue lock, because `reschedule_common()` hands it over, and took the PI lock of the thread it was about to run: the reverse. When the thread to be run is the thread being changed, CPU 1 holds its PI lock and waits for the run queue lock, CPU 2 holds the run queue lock and waits for the PI lock, and neither lock is ever released. Interrupts are off on both, so nothing else on them runs either.

The reverse order had been there as long as the hand-over, and had been read as harmless (`docs/repairs/261007/kernel-smp.md`) because no path held a Ready thread's PI lock and then took its run queue lock. The hook of the previous change is the first that does.

The test needs the thread being changed to be the one a reschedule is about to run, not the one that is running. Calling `override_base_profile()` on the running thread cannot meet it: that thread's PI lock is held by its own reschedule from the start. So the test has two threads ping-pong on one CPU and changes the other one each time.

**Change**
`pick_and_lock_next_thread()` takes the PI lock of the thread picked, and never waits for it with the run queue lock held. It tries the lock first, which is free in nearly every reschedule. If it is not:

```text
dequeue the thread       (Save | SkipClock)
release the run queue lock
spin until the PI lock is taken          <- nothing held but the outgoing thread's PI lock
take the run queue lock
enqueue the thread       (Restore | SkipClock)
pick again
```

The holder of the PI lock, waiting for the run queue lock, gets it while it is released and finishes. The pick is repeated because the queue may say something else by now. The lock is kept if the same thread comes out, and given up if another does. A directed yield's nomination is consumed by the pick, so it is put back when the thread picked was the one it named; otherwise the repeated pick would not find it.

The thread is taken out of the queue for the wait, and the reasons are what distinguish this from simply dropping the lock and spinning:
- With the run queue lock released, another CPU's idle thread can take a queued thread, run it and exit it, and a detached thread is then freed while this CPU spins on a lock inside it. Nothing in the lock keeps the thread alive. A thread that is out of the queue cannot be taken.
- A path that changes the thread meanwhile must know it is not in a queue. `on_thread_base_profile_overrided()` does: for a thread that is Ready and not active it only records the weight, since nothing is ordered by it, and the enqueue after the wait places the thread at the new one. Dequeuing it there would take a thread off a queue it is not in and leave the count and the total weight one thread short.

`switch_context()` asserts the lock instead of taking it. Everything after is as before: the lock travels across the switch and `complete_context_switch()` or `trampoline_handoff()` on the other side releases it.

Rejected:
- Try the lock under the run queue lock, and on failure release it, spin a pause and pick again, without touching the thread. It needs no change to the hook. But a lock released and taken again by the same CPU a few cycles later can win every round over a CPU that is waiting for it, and the order that decides is the cache line's, not the code's.
- Take the next thread out of the queue at the pick for good, and put it in at the switch. The disciplines take a thread out of their queue in `set_next_thread()`, and splitting that would be a change to `fair.cpp`, which is not this change's to make.
- Make the paths that hold a PI lock try the run queue lock and back off. All of `on_thread_init()`, the unpark and the affinity change would need the same, and each would have to drop and take the PI lock again, which is the lock the caller holds.

**Reference**
Zircon `Scheduler::RescheduleCommon()` (`zircon/kernel/kernel/scheduler.cc`): it drops the queue lock with `queue_guard.CallUnlocked()`, takes the next thread's chain lock by retrying `TryAcquire()` with `arch::Yield()`, and takes the queue lock back. The thread is out of its queue already, because `EvaluateNextThread()` has taken it, which is why it cannot be stolen meanwhile. Here the disciplines take it out one step later (`set_next_thread()`), so the same state is reached by `dequeue_thread()` and `enqueue_thread()` around the wait. Zircon's operations that invalidate the pick reschedule the CPU; here the pick is repeated.

**Verification**
`OverrideStress.NoDeadlockWhileTheTargetsSwitch`, SMP=4 under QEMU TCG, alone with `ktest sel=OverrideStress.*`:

| | boots | result |
|---|---|---|
| before, rr and Fair | 10 | 10 stuck, after 0 to 210 of 50000 changes |
| after, rr | 11 | 11 pass, 50000 changes in 646 to 746 ms |
| after, Fair | 11 | 11 pass, 50000 changes in 750 to 857 ms |

`boot_check.py --out out/pi`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 7/7 required), host tests 186 passed, ktest 108 passed, 0 failed, 17 skipped; `--out out/pi-fair --no-tests`: both images PASS. clang-tidy: no findings in the three C++ files. Not measured: the cost of the reschedule, which pays one `try_acquire()` more than it paid `acquire()`; and how often the waiting path runs.

**Deliberately not done**
- The lock protocol of the PI chain. Once chain locks that back off exist, `pick_and_lock_next_thread()` is a participant that cannot back off: it holds the outgoing thread's PI lock while it waits for the next one's. Zircon's `RescheduleCommon()` has a note about exactly this, and it is a thing to settle with the protocol, not before it.
- A reschedule of the CPU when a change outranks the running thread (still the step after).
- Fair: nothing in `fair.cpp` or `fair.hpp` changed. It is called with a dequeue and an enqueue it already served for the hook.
- Anything for a thread nominated by a directed yield that is out of the queue when it is picked: the nomination is put back, and the repeated pick returns the same thread once it is back in the queue.

**How it was found**
Reading `switch_context()` against the new hook, when the lock protocol of the PI chain was introduced to the user as the next step: the hook takes PI then run queue, and `switch_context()` takes run queue then PI. It was not run until the user asked for the reproduction first. The first versions of the test did not show it: the test thread slept between looks, and a sleeping thread's CPU goes idle and looks for work to steal, which takes a remote run queue lock with interrupts off, so it joined the hang and nothing reported it. The test thread spins now, so its CPU never goes idle. Reading the lockup report: `llvm-nm --numeric-sort` on `out/pi/kernel_x86.dbg.1/obj/kernel/products/bin/vmours.with-tests`, the addresses of the report in a bisect over the text symbols.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why does the hang need the thread being changed to be the one about to be switched to, and not the running one?
- Why is the thread taken out of the queue for the wait, when the run queue lock is released anyway?
- Why is the pick made again after the wait, and what would go wrong if the lock taken before were simply used?

## SchedulerState holds the schedule of its thread's discipline, and a call on a thread goes through it (2026-12-15)

**Files**
- `kernel/include/ours/task/scheduler_state.hpp` — `SchedulerState::m_schedule`, `schedule()`, `schedule_if_any()` and `recompute_profile()`; the constructor binds the schedule of the base profile's discipline
- `kernel/include/ours/task/schedule.hpp` — `find_schedule()` declared; the include of `run_queue.hpp` is gone, since `scheduler_state.hpp` includes this header now and `run_queue.hpp` includes `scheduler_state.hpp`
- `kernel/include/ours/task/rr.hpp` — includes `run_queue.hpp` itself; it used to get it through `schedule.hpp`
- `kernel/kernel/task/scheduler.cpp` — `find_schedule()` is a function of the namespace and not of the file; `schedule_of()` is removed; the calls that are on one thread go through its `schedule()`
- `kernel/kernel/task/scheduler_pi.cpp` — the hook, and the skeleton of `Pi::common()`, recompute through `recompute_profile()`

**Symptom**
None; a change of shape the user asked for. Every call to a discipline on a thread (`enqueue_thread`, `dequeue_thread`, `put_prev_thread`, `set_next_thread`, `yield_thread`, `on_thread_unpark` and the others) first read the thread's discipline, then asked `schedule_of()` for the schedule of it, a switch that answers through `normal_schedule()`, which under Fair is a function in another translation unit (`fair_schedule()`), and only then called.

**Cause**
The thread's discipline and the schedule that implements it were two facts kept apart, and the second was worked out from the first at every use. The comment at `on_thread_init()` gave the reason: nothing bound the one to the other, so there was no pointer to call through. The binding is what was missing, and it has a natural place: `m_profile.effective.discipline` decides the schedule, so the two have to change together, and the only places the effective discipline is written are the constructor and `Profile::recompute_effective_profile()`.

Two things differ from what the request said. The stored thing is a `ustl::Ref<Schedule>`, two words (the object and the table of its type), not a `Schedule *`: `Schedule` is an interface in the sense of `ustl::Dyn` and has no object of its own to point at, so a bare pointer could not dispatch. And storing it in `SchedulerState` closed an include cycle: `schedule.hpp` included `run_queue.hpp` for the `TA_REQUIRES(first.lock())` of its accessors, `run_queue.hpp` includes `scheduler_state.hpp`, and the state now needs the `Schedule` type. The accessors' annotations are in templates and name `RunQueue` only through a template argument, so they need the class complete where an accessor is used and not where the interface is declared. `schedule.hpp` takes its forward declaration from `scheduler_types.hpp` and no longer includes the run queue; whoever calls through a schedule includes `run_queue.hpp` (`rr.hpp` did not, and the build said so).

**Change**
```cpp
// before
schedule_of(ctx.discipline())->put_prev_thread(m_run_queue, prev);

// after
ctx.schedule()->put_prev_thread(m_run_queue, prev);
```

`recompute_profile()` is `m_profile.recompute_effective_profile()` followed by `m_schedule = find_schedule(discipline())`, and it is what the hook calls in place of the profile's own. The hook dequeues a thread before it recomputes and enqueues it after, so the dequeue goes through the schedule the thread had and the enqueue through the one it has: the same as before, when each call read the discipline when it was made, and now it is the field's value that says so.

An empty reference is a valid state, for a discipline nothing implements (Deadline). `schedule()` asserts it is not empty, as `schedule_of()` did; `schedule_if_any()` is for the one caller that has an answer for it, `select_target_cpu()`.

No call asks for a schedule by discipline any more. `pick_next_thread()` calls through the running thread's, and `unpark_preempt()` through the woken thread's, which in the branch that calls it has the running thread's discipline: the two were compared equal first.

**Reference**
Zircon has no counterpart: its `Scheduler` has no interface for a discipline, it branches on the thread's discipline (`IsFairThread()`, `IsDeadlineThread()` in `zircon/kernel/kernel/scheduler.cc`), and `SchedulerState` keeps the fair and the deadline state in one union (`zircon/kernel/include/kernel/scheduler_state.h`).

**Verification**
`boot_check.py --out out/pi`: dbg PASS (48 passed, 5 skipped), rel PASS (46 passed, 8 skipped, 7/7 required), host tests 186 passed, ktest 108 passed, 0 failed, 17 skipped; `--out out/pi-fair --no-tests`: both images PASS. `OverrideStress.NoDeadlockWhileTheTargetsSwitch` passes on both disciplines, and it is what takes the changed hook through a recompute and a re-enqueue 50000 times. clang-tidy: no finding on a line this change added. A `Thread` is 16 bytes larger. Measured afterwards, in `docs/perf/261215/schedule-ref.md`: a yield runs 6 instructions fewer of 2288 under round-robin and 97 fewer of 3154 under Fair.

**Deliberately not done**
- A change of discipline of a thread that is queued. The hook swaps the schedule between the dequeue and the enqueue, which is right, but only `Normal` is implemented, so no test makes a thread change discipline.
- A measurement of the gain in this change; it was made afterwards (`docs/perf/261215/schedule-ref.md`).

**How it was found**
The user's request, with the comment at `on_thread_init()` as the starting point.

**The user's prediction**
None; the user has paused predictions.

**Three questions you should be able to answer**
- Why are the thread's discipline and its schedule written in one function, and what would go wrong if a path wrote the effective discipline alone?
- Why is the stored thing a `ustl::Ref<Schedule>` and not a `Schedule *`?
- Why did storing it in `SchedulerState` need `schedule.hpp` to stop including `run_queue.hpp`?
