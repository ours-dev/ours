# volume outstanding repairs

## 1. Each retry round leaves the joined PVs' connections open

**Severity**
Low: a leaked connection to a driver per retry, at most about twenty over the five seconds.

**Symptom**
Latent, cannot be triggered today. When the first round finds one PV of a group and the second PV comes up later, the first round's client end to the first disk is never closed and the next round opens another.

**Cause**
`scan()` closes the ends of the devices it did not keep, but a joined PV's end is kept in `Scan`, and the retry loop replaces `found` without closing the previous round's ends (only the plain disk's is closed, by `release_plain()`).

**Change**
Close the joined ends of a round that did not complete before scanning again, the way `release_plain()` does for the plain disk. Ruled out: keeping the first round's connections and only probing the missing routes, which makes the scan stateful for a case that needs five seconds of wait to happen.

**Reference**
None, this project's own design.

**Acceptance**
A boot with two PV disks, the second one attached late, leaves one connection per driver (counted in the driver's client table).

## 2. The volume manager's retry deadline and pause are written in microseconds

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
