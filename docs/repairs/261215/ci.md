# ci outstanding repairs

## 1. CI does not run the kernel one-shot lateness test

**Severity**
Low: a device that is armed for the right time and fires late (a wrong rate conversion, say) would not turn CI red, though it turns a local `./ours test` red. That a timer is armed for its deadline and fires at all is checked on CI (`Timer.ShortTimersArmTheDeviceAndFire`).

**Symptom**
`./ours ci verify` and `./ours ci nightly` run `ktest` without `Timer.OneShotLatenessIsUnderAFifthOfATick` (`KTEST_SKIPPED` in `tools/ours/ci.py`), and the `ktest` line of a CI run says `1 left out`. On a CI runner 1 ms timers have fired a median of 4.2 to 8.2 ms late (at most 62 ms), against under 1 ms on a developer's machine.

**Cause**
The test judges the median lateness against a fixed bound, 2 ms, which tells a one-shot timer from one that waits for the 10 ms periodic tick (median lateness about 5 ms). A runner puts a one-shot timer's median on either side of 5 ms, so no bound separates the two. Nothing is wrong in the kernel; the measurement does not carry to that machine.

**Change**
Ruled out: raising `ONESHOT_MEDIAN_LIMIT`, for the reason above; measuring the machine first and judging against a multiple of it, since the load changes between the two measurements. None open on a shared runner: the test needs a machine whose emulator is run on time.

**Reference**
None, this project's own design.

**Acceptance**
`KTEST_SKIPPED` in `tools/ours/ci.py` is empty and a CI run of `ktest` passes ten times in a row.
