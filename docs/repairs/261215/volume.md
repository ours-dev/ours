# volume outstanding repairs

## 1. routing_checks reads a fresh LV's block 0 before btreefs has formatted it

**Severity**
Medium: a verification flake on the one-VG-disk machine, not a kernel fault.

**Symptom**
One boot in four of a fresh one-VG-disk image failed with `routing_checks: Block.Read: block 0 does not start with the disk's magic FAILED` and `routing_checks: 1 check(s) FAILED`; the next three boots of the same image passed. The three passing logs show `btreefs: serving the volume at /disk` printed just before `routing_checks: a logical volume, raw block checks skipped`.

**Cause**
QEMU boots every disk with `snapshot=on`, so each boot starts with an unformatted LV. `check_block()` reads block 0 through the volume manager and expects the `BTREEFS` signature, which `btreefs::mount_whole()` writes when it formats the LV. Nothing orders the two components: routing_checks reads whenever it runs, and when it gets there before the format, block 0 is zeroes. The path was not run against a build without the passthrough change, but that change does not touch the VG path.

**Change**
Make routing_checks wait for btreefs before the raw read: do the `/disk` file checks first (they reach btreefs, whose outgoing is served only after the mount), or retry the read a bounded number of times while block 0 is zero. Ruled out: formatting the LV in `scripts/make_vg_disk.py`, which would need btreefs's format code in Python.

**Reference**
None, this project's own design.

**Acceptance**
Twenty boots in a row with one VG disk (`DISK=<make_vg_disk image>`, rel, `--no-build --no-tests`) all report PASS.

## 2. Each retry round leaves the joined PVs' connections open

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
