# volume changes

## A disk with no PV header is served as it is, so a plain GPT disk reaches the filesystem again (2026-12-15)

**Files**
- `system/lib/volume/include/volume/passthrough_server.hpp` — new: `PassthroughBlockServer`, one disk behind `ours.block.Block`, every request forwarded with the disk's own LBAs and geometry; a request past the disk's end is refused before the disk is asked
- `system/lib/volume/BUILD.gn` — the `passthrough_server` target
- `system/lib/volume/test/lv_server_test.cpp` — five cases on the fake kernel (geometry, read, write, past the end, failing disk); `open_block()` pulled out of the LV fixture so both fixtures open the protocol the same way
- `system/lib/volume/test/BUILD.gn` — the test depends on the new target
- `system/service/volume-manager/volume_manager.cpp` — the scan keeps the first device that has no PV header and names a GPT; with no complete group that device is served through the passthrough server
- `system/service/volume-manager/BUILD.gn` — dependencies on `ours.gpt` and the passthrough target

**Symptom**
Booting the dev image with a plain GPT disk (`DISK=<make_gpt_disk image>`) printed `volume-manager: no complete group; resident`, `btreefs: no partition table: PeerClosed`, `btreefs: no volume to serve` and `routing_checks: disk checks not run (no block device)`: `/disk` was not mounted. Both images still reported PASS, rel with 7/7 required lines. It has been so since `exp/volume-manager` was merged on 2026-11-07.

**Cause**
The merge changed who owns the filesystem's block route. Before it, `kernel/products/image/dev/BUILD.gn` offered `ours.block.Block` from `#virtio-blk` to `#btreefs`; after it, the only route to `#btreefs` is from `#volume-manager`. The volume manager served a disk only when it carried a PV header and the group it named was complete, and it "skipped" every other disk, which meant that nobody served it any more. The 2026-11-07 record and RESULT say a plain GPT disk was "mounted the old way", but the old route was gone: nothing ever booted that shape and read the log.

The verifier could not catch it. `boot_check.py` requires `routing_checks: passed`, and routing_checks prints that line first and `disk checks not run` right after it, so a boot with `DISK=` set and no mounted volume still matched every required line (the item in `docs/repairs/261102/routing-checks.md`, fixed in `routing-checks.md` today). A claim about a boot shape needs the log line that proves it.

**Change**
The manager now hands an unclaimed disk on, so every block device still reaches the filesystem through it. In the scan, a device that fails the PV header read with `NotFound` and names a GPT is kept apart, with its client end open:

```cpp
// before: any device without a header was closed and forgotten
if (read_pv_header(kept, header) != Status::Ok) {
    auto _ = ours::handle_close(client_end);
    continue;
}

// after: the first one that names a GPT is the fallback
if (found == Status::NotFound && scan.plain == nullptr && names_gpt(kept)) {
    scan.plain = &kept;
    scan.plain_end = client_end;
    continue;
}
```

`main` serves it when no complete group formed, under the same name and through the same outgoing directory as an LV, after asking its geometry once and refusing a block that is not 512 bytes. A group that completes closes the plain disk's end; so does each retry round before it scans again, so a round never leaves a connection behind. The device clients are now indexed by route (`DEVICE_CLIENTS[route_index]`), not by the count of joined PVs: otherwise the next route's client would be constructed over the plain disk's.

Why the GPT gate: `btreefs::mount_whole()` formats a device when `open()` answers `NotFound`, and a device that names no partition table takes the whole-volume path. Serving every device without a PV header would therefore have btreefs format a blank disk, a foreign filesystem's disk, or a PV whose header is damaged. With the gate the manager serves exactly the disks from which btreefs can read a table, which is what it could mount before the merge.

Options ruled out:
- Route `#virtio-blk` to `#btreefs` again and let btreefs try the LV first: btreefs would know two sources, and the rule that the filesystem addresses logical space only through the manager would be broken at the first plain disk.
- A passthrough mapping inside `VolumeGroup`: the mapping starts at extent 1 (LBA 2048) so the header fits before it, which an identity mapping cannot do without a second kind of group.

**Reference**
Linux: an LVM scan claims only devices that carry a PV label (`pv_read()` on the label in the first four sectors) and leaves every other block device to be used as it is; here every device goes through the manager, so the manager has to hand the unclaimed one on. The server itself is `block_server::BlockServer` with a one-call `start()`, like `LvBlockServer`.

**Verification**
Build clean; clang-tidy clean on `volume_manager.cpp` and on the new fixture's lines. Host tests: 186 passed (`lv_server` 10: the five LV cases and the five new ones). Boots of `out/vg-regress.x86`, rel image, `snapshot=on`:

| Machine | Result | The lines that prove it |
|---|---|---|
| plain GPT disk | PASS 7/7 | `volume-manager: serving the disk as it is`, `routing_checks: a GPT disk, plain checks skipped`, `btreefs: serving the volume at /disk` |
| one VG disk | PASS in 3 of 4 boots | `volume-manager: serving LV root`; the fourth failed, see below |
| two VG disks (`DISK` + `NVME_DISK`) | PASS 7/7 | one boot |
| no disk | PASS 7/7 | `volume-manager: no complete group, no plain disk; resident` |
| blank disk (control) | not served | `routing_checks: disk checks not run` |

The full `boot_check` of the plain GPT disk also ran the kernel tests: dbg 48 passed, `ktest` 108 passed and 17 skipped. The one failing VG boot printed `routing_checks: Block.Read: block 0 does not start with the disk's magic FAILED`: routing_checks read the fresh LV's block 0 before btreefs had formatted it. That path is not touched by this change, but no build without the change was run to compare; the race is item 1 in `docs/repairs/261215/volume.md`. Not measured: what the extra IPC hop and copy cost a plain disk.

**Deliberately not done**
- More than one plain disk, hotplug, or choosing a disk by anything but route order: the first plain disk in route order is served, which on a machine with `DISK` alone is the disk btreefs had before the merge.
- A lone `NVME_DISK` with a GPT is now served as the filesystem's disk (before, the nvme route went to routing_checks only). Not booted.
- A shorter wait: a plain-disk boot waits the same five seconds a diskless one does before the manager answers, because the retry loop cannot tell a device that is absent from one that is not up yet.
- The robustness items found in the same file (`pv_index`, leaked connections): `docs/repairs/261215/volume.md`.

**How it was found**
From the question of how usable the merged branch was. `git show b78457228^1:kernel/products/image/dev/BUILD.gn` showed the `#virtio-blk` to `#btreefs` offer that the merge removed; a boot with `DISK=gpt.img` and `grep -a` on `rel.log` (the log has NUL bytes) showed the four lines in the Symptom while `boot_check` printed PASS.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does the manager serve a header-less disk only when it names a GPT, and what would btreefs do to a device that names none?
- Why did `boot_check` print PASS on a boot where `/disk` was never mounted?
- Why are the device clients indexed by route, and what would have happened to the plain disk's client with the old index?
