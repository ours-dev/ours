# volume outstanding repairs

## 1. The volume manager's retry deadline and pause are written in microseconds

**Severity**
Medium: the bounded wait for a driver that comes up late is a thousand times shorter than written, so a machine whose driver claims its disk after the first scan has no volume. Today's start order keeps every machine shape passing.

**Symptom**
Latent, cannot be triggered today. `main()` ends the retry at `now - started > 5'000'000` and pauses between rounds for `clock_get_monotonic() - now < 250'000`, and its comments say five seconds and a quarter of a second. `clock_get_monotonic()` is nanoseconds since boot (`system/public/ours/syscalls/time.gni`), so the deadline is 5 ms and the pause 250 µs.

**Cause**
The two numbers were written as microseconds, and nothing names the unit: they are bare integers compared with an `Instant`, which is an `i64` of nanoseconds.

**Change**
Name them as nanosecond constants (5'000'000'000 and 250'000'000) beside the loop. This is a decision for the user before it is a fix: with the wait as written, a machine with no disk attached has no `ours.block.Block` for five seconds, so `btreefs` and every `/disk` open wait the whole deadline on every diskless boot. The options are to accept that wait, or to wait only when a route offers a block protocol and no disk was claimed yet.

**Reference**
None, this project's own design.

**Acceptance**
With the driver's first rescan delayed by one second, the volume is still served; and the diskless boot's time to `routing_checks: passed` is stated in the change record, whichever option is taken.
