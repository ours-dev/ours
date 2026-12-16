# routing-checks changes

## boot_check fails a boot with a disk attached whose disk checks did not run (2026-12-15)

**Files**
- `.agents/skills/verify/scripts/boot_check.py` — `ABSENT_WHEN_ATTACHED`, the per-boot `unexpected` list, the verdict line and the stop rule
- `.agents/skills/verify/SKILL.md` — the failure table gains the new verdict
- `docs/repairs/261102/routing-checks.md` — deleted, its one item is fixed

**Symptom**
With `DISK=<file>` set, a boot whose block stack was broken (a driver that exits, a route that dies, btreefs finding no volume) still printed `rel PASS ... 7/7 required`. The plain-GPT regression of `volume.md` was exactly that case: `/disk` was never mounted and the verdict was green.

**Cause**
`REQUIRED` is a list of lines an image must print, and it does not depend on how the boot was invoked. routing_checks prints `routing_checks: passed` and, on the next line, `routing_checks: disk checks not run (...)` when no volume was mounted; the first line satisfies the matcher and the second sits unread beside it. The verifier knows whether it attached a disk (`DISK` is in its environment, and it hands the environment to `qemu_boot.py`) but the matcher could only say "this line must appear", never "this line must not appear when a disk was attached". The image cannot say it itself: only the boot knows whether a disk was attached.

**Change**
A table of lines that are failures when the named variable is set, checked as each line of the log arrives:

```python
ABSENT_WHEN_ATTACHED = {
    "DISK": "routing_checks: disk checks not run",
}
```

`Boot` keeps the entries whose variable is set in `forbidden`, appends each match to `unexpected`, and `verdict()` answers `"<line>" with DISK attached: the pass is not a disked pass`. The stop rule treats `unexpected` as it treats a FAILED line, so a boot whose verdict is decided is not held until its timeout. The component's line stays out of `REQUIRED`: a diskless boot must keep passing, and with `DISK` unset the table is empty.

Ruled out: a second required token the component prints only when the disk checks ran (`routing_checks: disk checks passed`). It would make the component's verdict depend on the boot's shape, and `boot_check` knows the shape better than the booted image does.

**Reference**
None, this project's own design.

**Verification**
Rel image of the tree with the passthrough change, `--no-build --no-tests`:

| Boot | Verdict |
|---|---|
| `DISK` = plain GPT disk | PASS 7/7 |
| `DISK` = one VG disk | PASS (3 of 4 boots, see `docs/repairs/261215/volume.md` item 1) |
| `DISK` + `NVME_DISK` = two VG disks | PASS 7/7 |
| `DISK` = 64 MiB of zeroes (nothing the manager serves) | FAIL: `"routing_checks: disk checks not run" with DISK attached: the pass is not a disked pass` |
| no disk | PASS 7/7 |

The failing row is the one the old verifier passed. The same boot before the passthrough change (plain GPT disk, no verifier change) was the PASS 7/7 of `volume.md`'s Symptom.

**Deliberately not done**
- `routing_checks: nvme checks not run (no nvme device)` for `NVME_DISK`: one more entry in the same table, but the NVMe path is behind the open item in `docs/repairs/261107/nvme-deallocated-reads.md`, and it was not booted here.
- The `device tree` signal routing_checks prints in the same shape: the same table takes it when someone needs it.

**How it was found**
The item was filed on 2026-11-02 when the component started printing the signal. It was fixed now because `volume.md`'s regression passed the old check.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why can the image not decide that a pass without disk checks is a failure, and who can?
- Why is the line left out of `REQUIRED` instead of being demanded in a second form?
- What does a boot with no disk attached do under the new table, and why must it?
