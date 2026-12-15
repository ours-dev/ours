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
