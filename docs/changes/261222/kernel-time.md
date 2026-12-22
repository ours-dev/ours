# kernel-time changes

## The hold-off after a slow pass covers every pass, not only the device's arming (2026-12-22)

**Files**
- `kernel/kernel/time/timer_queue.cpp` — `pop_expired_locked()` returns nothing while `now < m_hold_off_until`
- `kernel/include/ours/time/timer_queue.hpp` — the comments say the hold-off is on when timers run
- `kernel/tests/timer_test.cpp` — the hold-off check: B is armed from A's callback, half of the trials end the slice with A's pass, and the passes from A to B are counted

**Symptom**
`Timer.ForwardLatenessHoldOffAndRestartCancel` failed intermittently: 6 of 8 runs alone with `SMP=1`, and 8 of 8 with each trial logged, the next timer 21 to 1764 us after a 2000 us pass where 1800 us is the least allowed.

**Cause**
`m_hold_off_until` was applied only where the device is armed (`earliest_deadline_locked()`). The preemption deadline is exempt, so the end of a slice still interrupts, and that pass popped every expired timer, the held ones included. Each of the eight failing trials logged had one slice end between A's pass and B, and no passing trial had one. A slice end that falls during the slow callback interrupts as soon as the pass ends, so the thread got none of the time the hold-off is for (the gaps of about 20 us). A periodic slow timer on a CPU whose slices are shorter than its callback would have had the same.

**Change**
Before:

```cpp
auto TimerQueue::pop_expired_locked(TimePoint<> now) -> Timer * {
    for (auto &base: m_bases) {
```

After:

```cpp
auto TimerQueue::pop_expired_locked(TimePoint<> now) -> Timer * {
    if (now < m_hold_off_until) {
        return nullptr;
    }
    for (auto &base: m_bases) {
```

The arming side stays: without it the device is armed for a deadline already past and interrupts over and over until the hold-off ends (110 and 137 passes in two runs). This applies in Periodic mode as well, where the arming side never did: a tick within the hold-off runs no timer, so after a pass longer than about half a tick the timers wait one tick more.

Rejected: discarding, in the test, the trials in which a slice ended (repair item 8 of `261010/kernel-time.md` proposed it on the likely reading that the kernel was right). The thread is not left its time in exactly those trials, so the test was reporting a real fault.

**Reference**
None, this project's own design: the hold-off's trigger and length are (`261021/kernel-time.md`).

**Verification**
- The new check against the old kernel code: 3 of 3 runs fail, exactly the 6 trials of 12 that end the slice, the next timer 21 to 26 us after the pass.
- With the change: 30 of 30 runs with `SMP=1`, host load average 5 to 34, the next timer 2060 to 2582 us after the pass, 1 pass from A to B.
- With the arming side taken out: the check fails on the number of passes.
- `boot_check.py` on a worktree at `b3903bc5f` with this change alone: dbg and rel PASS, host tests 198 passed, `ktest` 167 passed, 40 skipped.
- `time_oneshot=false`: both images boot; `ktest` 161 passed, 1 failed, `Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity`, which fails 9 of 10 runs there without this change too.
- `format_cpp.py --check` clean; `clang-tidy` reports nothing in the two `.cpp` files.

**Deliberately not done**
- Holding off the preemption deadline: the end of a slice is the thread's own time.
- The CI skip of this test (`261215/ci.md` in `docs/repairs/`): it is for the lateness bound on a slow runner, not this.

**How it was found**
Each trial logged the gap, the passes and the change in `num_preemption_deadlines_passed()`. The other failure seen with it, "B fell due during A's pass" in no trial, was not reproduced: by the code it needs A's interrupt 1.5 ms late in all six trials, which arming B from A's callback rules out.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does holding the device off not hold the timers off?
2. Why did some gaps come out at 20 us and others at 500 us?
3. What goes wrong if only the running side is kept?
