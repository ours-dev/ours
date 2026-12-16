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

## Title: check_disk decides there is no disk from the root's first answer, not from the Open (2026-12-15)

**Files**
- `system/service/init/test/routing_checks/routing_checks.cpp` — `check_disk()` lists the root of `/disk` before it takes the disk for there, and skips on `PeerClosed` or `NotFound`

**Symptom**
Once in a while a boot with no disk failed on rel with `routing_checks: /disk file write = PeerClosed (expected Ok) FAILED`, and 6/7 required lines. It was seen once in the first full run after the one-CPU tick change (`kernel-time.md`); ten diskless rel boots of the same build, and the full run repeated, passed. With btreefs held for 300 ms before it exits, the boot failed every time, 3 of 3.

**Cause**
`fsio::open()` is one-way: it writes the Open on the directory and returns Ok, and a failure is the epitaph that the first call on the new handle reads. `check_disk()` took "the Open returned Ok" for "there is a disk", set `DISK_CHECKS_RAN`, and went on to the file's Open (also one-way) and its first write, which is where the answer was read.

On a machine with no disk that answer is btreefs giving up. The volume manager scans, finds nothing and returns; btreefs then fails to mount, prints `no volume to serve` and closes its directory request, and from then on the route answers `NotFound`. Between the Open being written and that close there is a window of a few milliseconds, and `routing_checks` is in it when it reaches `check_disk()` early enough: the Open is accepted, the filesystem goes away, and the write answers `PeerClosed`. The skip case, an Open that fails at once, only happens to the run that arrives after the close.

The order of the checks changes the width of the window, not whether there is one. `3bdb95805` moved `check_disk()` before `check_block()` so that a disk is formatted before its block 0 is read, which made the window wider; with `check_block()` first, which waits for the volume manager's `NotFound`, the same 300 ms probe still failed 3 of 3, because btreefs reacts to the volume manager after that answer, not before it.

**Change**
The first call on the root is made before anything depends on the disk:

```cpp
// before
// Past this line the disk suite is really running ...
DISK_CHECKS_RAN = true;

// after
auto root_listing = std::array<u8, 512>{};
auto const answered = status_of(fsio::read_dirents(root.unwrap(), root_listing));
if (answered == Status::PeerClosed || answered == Status::NotFound) {
    // the same "no disk directory ... skipped" line, then close the root and return
}
// Past this line the disk suite is really running ...
DISK_CHECKS_RAN = true;
if (!expect("/disk root listing", answered, Status::Ok)) { /* close the root, return */ }
```

The listing is answered by the filesystem once it serves, and by its going away when it has no volume, so the check no longer depends on who is faster. A filesystem that fails some other way is a failure of the check, as it was. A disk machine whose filesystem never serves still ends with `DISK_CHECKS_RAN` false, and the verifier's `disk checks not run` line fails it: that row of the table in the earlier entry on this file is unchanged.

Rejected:
- Putting `check_block()` back in front: measured above, it narrows the window and leaves it.
- A pause before `check_disk()`: a guess at how long btreefs takes.
- Waiting for btreefs to exit: the component framework has no call that says a component has finished starting or given up.

**Reference**
None, this project's own design. The contract is the one `fsio::open()` documents: the answer to a one-way Open is read by the first call on its handle.

**Verification**
- Build and clang-tidy on the file: ok, no diagnostic on the changed lines.
- With a temporary 300 ms busy-wait before btreefs closes its directory request on the no-volume path (a worktree edit, reverted): before the change 3 of 3 diskless rel boots failed with `/disk file write = PeerClosed`; after it 3 of 3 passed with `routing_checks: no disk directory (PeerClosed), skipped`.
- Boots, final code:

  | Boot | dbg | rel |
  |---|---|---|
  | `DISK` = plain GPT disk, full check | PASS 48 passed | PASS 7/7; host-tests 186 passed, ktest 109 passed |
  | `DISK` = one VG disk | PASS | PASS 7/7 |
  | no disk | PASS | PASS 7/7 |
  | `DISK` + `NVME_DISK` = two VG disks | PASS | PASS 7/7 |
  | `DISK` = 64 MiB of zeroes | PASS | FAIL, `"routing_checks: disk checks not run" with DISK attached`, as intended |

- Not measured: a slow mount on a machine with a disk under the new first call. It waits on the listing where the first write used to wait, so it should be as it was.

**Deliberately not done**
- The same wait for `/dev` or the block checks: they open and read at once, and a skip there is decided by the read's own answer.
- A retry of the listing: the answer is final, a filesystem that has gone does not come back.

**How it was found**
A full verify failed once on rel, and its log had `btreefs: no volume to serve` and `init: volume-manager exited with 0` before the failing line: the filesystem had given up after the Open was accepted. A 300 ms delay before btreefs's close made the boot fail every time, and repeating it with the old check order failed as well, which put the race in `check_disk()` and not in the reorder.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does `fsio::open()` returning Ok say nothing about whether a filesystem is serving, and where does the answer arrive?
- Why does a boot with no disk pass when `check_disk()` arrives after btreefs has closed its directory, and fail when it arrives before?
- What stops the first call on the root from hiding a disk machine whose filesystem never came up?
