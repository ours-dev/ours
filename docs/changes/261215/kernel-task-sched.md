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
