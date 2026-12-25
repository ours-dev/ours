# ci outstanding repairs

## 1. CI does not run the kernel timer-latency test

**Severity**
Medium: a regression in how late timers fire would not turn CI red, though it still turns a local `boot_check.py` red.

**Symptom**
`scripts/ci.py` runs `ktest` without `Timer.ForwardLatenessHoldOffAndRestartCancel` (`KTEST_SKIPPED`), and the `ktest` line of a CI run says `1 left out`. The nightly run (`./ours ci nightly`) leaves it out too. On a CI runner, timers fire a median of 4189 us late (maximum 6758 us), against 281 us on a developer's machine.

**Cause**
The test judges lateness against a fixed bound, which is how a one-shot timer is told from a periodic one (a 5 ms tick, whose median lateness is about 5 ms). A runner about fifteen times slower puts a one-shot timer's median at 4.2 ms, so no bound separates the two, and loosening it only makes the test unable to fail. Nothing is wrong in the kernel; the measurement does not carry to that machine. The test fails on every run there.

**Change**
Ruled out: raising `ONESHOT_MEDIAN_LIMIT`, which cannot work for the reason above. Open: have a test measure the machine first (a one-shot timer's median lateness with nothing else running) and judge a run against a multiple of it, or compare the one-shot and the periodic modes with each other in the same run, so that the answer does not depend on the machine's speed. Either is a change to the test's design, to be decided with the user before it is written.

`TickBroadcast.ServesTicksThroughAGroup` was left out for the same reason until it stopped judging lateness (`docs/changes/261223/kernel-time.md`). That way is closed here: how late a timer fires is what this test is about.

**Reference**
None, this project's own design.

**Acceptance**
`KTEST_SKIPPED` in `scripts/ci.py` is empty and a CI run of `ktest` passes ten times in a row.
