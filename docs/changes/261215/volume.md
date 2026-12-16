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

## A PV index read from a disk can no longer index past the end of a table (2026-12-15)

**Files**
- `system/lib/volume/include/volume/volume.hpp` — `MAX_PVS` moves here from `lv_server.hpp`, the group's table is sized by it, and the comments of `encode_header()`, `decode_header()` and `add_pv()` name the bound
- `system/lib/volume/src/volume.cpp` — `encode_header()`, `decode_header()` and `add_pv()` refuse a `pv_index` of `MAX_PVS` or more with `InvArgs`
- `system/lib/volume/include/volume/lv_server.hpp` — the constant is gone; `start()` answers `NotFound` for a run whose PV has no connection, before the first PV call; the constructor says an entry may be null
- `system/service/volume-manager/volume_manager.cpp` — the client list is `volume::MAX_PVS` long and filled only from headers the group accepted, and the span handed to the server runs to the highest index that joined
- `system/lib/volume/test/volume_test.cpp`, `system/lib/volume/test/lv_server_test.cpp` — tests for each refusal, for a group with a hole in its indices, and for a server with no connection for one PV

**Symptom**
Latent, cannot be triggered today: it needs a header with a valid CRC whose index is wrong, which only a faulty maker or a hand-edited disk produces. Three shapes, all in `main()` of the component:
- A header with `pv_index` 2 to 7 joined the group (`add_pv()` took up to eight PVs and never looked at the index), and `pv_clients[pv_index]` wrote past the end of a two-element array on the stack.
- A group whose only attached PV had index 1 and whose segments all sat on it was complete, but the span of clients was cut to `first(found.count)` = 1 element, so the server's slot 1 stayed null and the first request dereferenced it.
- Two disks that named one `pv_index`: `add_pv()` refused the second, but the component stored its client in the same slot, so the first disk's requests went to the second disk.

**Cause**
The component treated the indices of the joined headers as exactly 0 to count-1, and used a number the disk chose as an array subscript. Nothing between the disk and the subscript held the number to a bound: `decode_header()` read 32 bits into `pv_index`, `add_pv()` bounded how many PVs joined and not what they were called, `is_complete()` asks only that every segment's PV joined. Each layer owned a different fact (the codec what a header may say, the group which PVs joined) and the one invariant the subscript needed, an index below the table's length, belonged to nobody. It now belongs to the codec and the group, which both refuse it, so the component can trust it; and the component stops trusting the other half, which PV a client answers for, by taking only what the group accepted.

**Change**
The bound, in the codec and in the group (a header built in memory is held to what a header read from a disk is):

```cpp
if (header.lv_count > MAX_LVS || header.segment_count > MAX_SEGMENTS ||
    header.pv_index >= MAX_PVS) {
    return ustl::err(Status::InvArgs);
}
```

The component, before and after:

```cpp
// before: indexed by a number from the disk, span cut at the count
std::array<prot::block::Client *, MAX_PVS> pv_clients{};   // MAX_PVS == 2 routes
for (auto index = usize{0}; index < found.count; ++index) {
    pv_clients[found.headers[index].pv_index] = found.clients[index];
}
auto const pv_span = std::span{pv_clients}.first(found.count);

// after: the table's own length, accepted headers only, span to the highest index
std::array<prot::block::Client *, volume::MAX_PVS> pv_clients{};
auto pv_length = usize{0};
for (auto index = usize{0}; index < found.count; ++index) {
    if (!found.joined[index]) {
        continue;
    }
    auto const at = usize{found.headers[index].pv_index};
    pv_clients[at] = found.clients[index];
    pv_length = std::max(pv_length, at + 1);
}
```

Ruled out: making `is_complete()` require the indices to be dense from 0. Density is not an invariant of a volume group: a PV 0 that carries no segment and is not attached leaves a group that still maps through PV 1, and refusing it would refuse a working volume. The list has holes instead, and the server answers `NotFound` for a run that lands on one, where it used to dereference it.

**Reference**
None, this project's own design.

**Verification**
Host tests: `volume` 16 (was 15) and `lv_server` 11 (was 10); clang-tidy has nothing to say about the changed lines. The new cases: decode accepts index 7 and refuses 8 and 0xFFFFFFFF (with the CRC recomputed, so the bound is what refuses); encode accepts 7 and refuses 8; `add_pv()` refuses `MAX_PVS` with room left in the table and leaves the group as it was; a group whose only PV is index 1 is complete and maps to PV 1; an LV server with no connection for PV 1 answers `NotFound` for a read on PV 1's extent, still reads PV 0's, and refuses a write across the seam whole, leaving PV 0 untouched. Boots of the rel image after the change, same machines as the entry above: plain GPT disk PASS 7/7 (full `boot_check`: host tests 186, `ktest` 108 passed and 17 skipped), one VG disk PASS, two VG disks PASS, no disk PASS, blank disk FAIL as the verifier now demands. Not booted: two disks that name one `pv_index` (`make_vg_disk.py` numbers its images in order, so no maker produces them) and a header with an out-of-range index on a real disk; both are host-tested at the codec and the group, but not at the component's `main()`, which no host test runs.

**Deliberately not done**
- The leaked connections of a retry round: item 2 of `docs/repairs/261215/volume.md`.
- A host test of the component's own client-list code: it lives in `main()`, and moving it into a function only to test it was not asked for.

**How it was found**
By reading `main()` while judging how usable the merged branch was: `pv_clients[found.headers[index].pv_index]` indexes a two-element array with a field of a disk. The third shape came out of the same lines once the fix needed to say which header's client goes where.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Which two places now refuse an index of `MAX_PVS`, and why is refusing it in the codec alone not enough?
- Why does the client list have holes instead of `is_complete()` requiring dense indices, and what answers a request that lands on a hole?
- What went to the wrong disk when two disks named one index, and how does the `joined` flag stop it?

## routing_checks formats the logical volume before it reads it raw (2026-12-15)

**Files**
- `system/service/init/test/routing_checks/routing_checks.cpp` — `main()` runs `check_disk()` before `check_block()`, and the comments of both say why the order is the point
- `docs/repairs/261215/volume.md` — the fixed item is deleted, and a new one records the unit of the volume manager's retry deadline

**Symptom**
One boot in four of a fresh one-VG-disk image failed with `routing_checks: Block.Read: block 0 does not start with the disk's magic FAILED`; the next boots of the same image passed.

**Cause**
`check_block()` reads block 0 of the logical volume and expects the `BTREEFS` signature, which `btreefs` writes when it mounts a volume that holds none: mounting a fresh volume is formatting it. QEMU attaches every disk with `snapshot=on`, so each boot starts with an unformatted volume. Nothing ordered the read against the mount: routing_checks read whenever its earlier checks were done, and when `btreefs` was later than that, block 0 was zeroes. The two components share no handshake, and the check had been written for an image on which the block device was the plain disk, whose magic is there from the first byte.

**Change**
The order of two calls in `main()`, with the reason in a comment:

```cpp
check_cwd();
check_disk();
check_block();
check_nvme();
```

`check_disk()` opens `/disk`, a directory `btreefs` serves only after its mount, so the open is answered after the format, and by then block 0 holds the signature that `check_block()` accepts. Where `btreefs` finds no volume to serve it exits, the open fails, and the check skips as it did before; the verifier's `routing_checks: disk checks not run` line still fails a boot with a disk attached.

Ruled out, as in the repair item: retrying the raw read while block 0 is zero, which lets a check wait on a state it cannot tell from a broken volume, and formatting the volume in `scripts/make_vg_disk.py`, which needs `btreefs`'s format code in Python.

**Reference**
None, this project's own design.

**Verification**
The repair item's acceptance, twenty passing boots in a row, cannot tell the fix from its absence: twenty boots of the old order passed too (the flake did not show in them), and twenty of the new order passed. So the race was made on demand: `btreefs` got a temporary six-second busy-wait before `mount()`, in the working tree and never committed.
- Old order, delayed mount: 2 of 2 boots FAIL with the exact message above.
- New order, same build: 3 of 3 boots PASS, the shell finishing at about 10 s instead of 5 s, which is the open of `/disk` waiting for `btreefs`.
The probe was then removed. Full `boot_check` with a one-VG disk: dbg PASS (48 passed, 5 skipped), rel PASS 7/7, host tests 186, `ktest` 108 passed and 17 skipped. The matrix of machine shapes on the final build: plain GPT disk PASS, one VG disk PASS, two VG disks PASS, no disk PASS, blank disk FAIL as the verifier demands. Not run: a single-CPU boot, which fails on every try in this tree with `tick device I8253 failed and no other device can serve it` before any of this code runs.

**Deliberately not done**
- The leaked connections of a retry round and the unit of the retry deadline: items 1 and 2 of `docs/repairs/261215/volume.md`.
- A handshake between routing_checks and `btreefs`: the open of `/disk` already is one, and a second would be a mechanism for a test.

**How it was found**
The first boot of a one-VG disk after the passthrough change failed once in four; the repair item was written from that log, and the delay probe came from asking why twenty boots could not show the fix. Looking for the probe's unit turned up the retry deadline's: the 8'000'000 first written for eight seconds was eight milliseconds, and the volume manager's `5'000'000` next to a comment about seconds is the same mistake.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why does the open of `/disk` come back only after the format, and what does it return when `btreefs` found no volume?
- Why did twenty passing boots of the old order prove nothing, and what did the delayed mount change about the experiment?
- What does `check_block()` expect in block 0 of a volume, and who writes it?

## A retry round gives back the connections it opened (2026-12-15)

**Files**
- `system/service/volume-manager/volume_manager.cpp` — `release_joined()` is new, `release_plain()` and the path of a device that is not ours destroy the client instead of closing its handle behind it, `Scan::plain_end` is gone, and the retry loop gives a round's ends back before its pause
- `docs/repairs/261215/volume.md` — the fixed item is deleted

**Symptom**
With a temporary probe that forced six scan rounds on one VG disk, rounds 0 and 1 found the PV and rounds 2 to 5 found nothing, and the component ended with `no complete group, no plain disk; resident`, so the boot failed the verifier's `routing_checks: disk checks not run`. Today the retry hardly runs, because its deadline is 5 ms (item 1 of `docs/repairs/261215/volume.md`); with the deadline as written, a machine whose first round did not complete would lose its disk this way. The repair item had it as Low, "a leaked connection per retry": the third round is where it stops being a leak.

**Cause**
`scan()` constructs each device's client in place on a static slot of `DEVICE_CLIENTS`, and the PVs that joined keep theirs. The retry replaced `found` with the next `scan()` and never gave the old clients back, and the next `scan()` constructed a new client over the same slot while the old one still held its end. A client's end closes only in the destructor of its `rpc::Channel`, which a static slot never runs, so each round left one connection per PV open. `virtio_blk.cpp` serves `MAX_CLIENTS = 2` connections: with the first two leaked, the third round's connect found no place, and the PV was not there to read. The code that did close an end had done it by the raw handle after the client was constructed on it, which worked only because no destructor ever ran to close it a second time.

**Change**
A client owns its end, and destroying the client is how a connection is given back. The retry loop does it for a round that did not complete, before the pause, so the driver has the pause to notice the peer closing and free the place:

```cpp
group = volume::VolumeGroup{};
release_joined(found);
release_plain(found);
// the pause, then:
found = scan();
```

```cpp
auto release_joined(Scan &found) -> void {
    for (auto index = usize{0}; index < found.count; ++index) {
        std::destroy_at(found.clients[index]);
        found.clients[index] = nullptr;
    }
    found.count = 0;
}
```

`release_plain()` and the branch of `scan()` that drops a device that is neither a PV nor a GPT disk do the same instead of `handle_close()`, so there is one way to give a connection back and a slot is constructed again only after its client was destroyed, as `LazyInit` asks.

Ruled out: closing the joined ends by raw handle, as the repair item proposed, which needs a second array of handles kept beside the clients and leaves the client holding a handle another call closed; and keeping the first round's connections and probing only the routes still missing, which makes the scan stateful.

**Reference**
None, this project's own design.

**Verification**
A probe that forced six rounds (temporary, never committed), on the one-VG disk: before the change rounds 0 and 1 found 1 PV and rounds 2 to 5 found 0, the boot FAILED; after it every round found 1, the boot PASSED and `btreefs: serving the volume at /disk` followed. On the plain GPT disk, the same probe: every round found the plain disk, so it is released and found again each time, and `volume-manager: serving the disk as it is` followed, PASS. Without the probe: clang-tidy has nothing to say, and the matrix of machine shapes passes as before (plain GPT disk with the full `boot_check`: dbg 48 passed and 5 skipped, rel 7/7, host tests 186, `ktest` 108 passed and 17 skipped; one VG disk, two VG disks and no disk PASS; the blank disk FAILS as the verifier demands). Not tested: a second PV that comes up late, which needs the deadline of item 1 first.

**Deliberately not done**
- The connections of the PVs of a group that never completed, while a plain disk is served: they stay open for the process's life, one per PV, not one per round.
- A host test of `scan()`: it lives in the component's anonymous namespace, which no host test reaches, and the probe is the evidence.
- The unit of the retry deadline: item 1 of `docs/repairs/261215/volume.md`.

**How it was found**
Reading the retry loop for the passthrough change, where `found = scan()` replaces a round that still holds open clients. The severity was a guess until the probe showed the third connect refused.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Why did the third round find no PV when the first two did, and where does the number that decides it live?
- What closes a client's end, and why did the old `handle_close()` after the client was built work only because no destructor ever ran?
- Why are the ends given back before the pause and not after it?

## The volume manager scans once: a route answers only after its driver's first rescan (2026-12-15)

**Files**
- `system/service/volume-manager/volume_manager.cpp` — the retry loop, its deadline and pause, `release_joined()` and the `ours/time.hpp` and `ort/spin_hint.hpp` includes are deleted; `main()` scans once and says why in a comment
- `docs/repairs/261215/volume.md` — deleted: its last item was the retry deadline, and there is no deadline now

**Symptom**
The repair item was that `main()` ended its retry at `now - started > 5'000'000` and paused for `250'000`, which its comments called five seconds and a quarter of a second, against a clock in nanoseconds: 5 ms and 250 µs. Nothing failed, because the retry had nothing to wait for.

**Cause**
The loop rested on a premise that is false for the drivers in this tree. The comment said that a driver's block protocol appears in its outgoing only once its first rescan has claimed the disk, and the loop read that as a scan that can find a route empty and must try again. But `virtio_blk.cpp` and `nvme.cpp` end `main()` the same way: serve the outgoing (the control protocol only), run the boot's first rescan, then `loop.run()`. An Open of `ours.block.Block` is answered by that Loop, so it waits in the channel until the rescan is done; when the connect returns, a disk the machine carries is already there, and `NotFound` means the machine has none. Fixing the unit would not have fixed a bug: it would have made every diskless boot wait five seconds for a gap that does not exist.

**Change**
One scan, then the group is assembled from what it found:

```cpp
auto group = volume::VolumeGroup{};
auto found = scan();
for (auto index = usize{0}; index < found.count; ++index) {
    auto const added = group.add_pv(found.headers[index]);
    found.joined[index] = added == Status::Ok;
    // a refusal is logged
}
auto const has_group = group.is_complete();
```

The comment that replaced the loop's gives the ordering the single scan relies on, so a driver that one day served its Loop before its first rescan breaks a comment that says where to look.

Ruled out, in the order they were discussed:
- Only fixing the unit (5 s and 250 ms): every diskless boot, the standard verify's three, waits five seconds.
- A shorter measured deadline: still a guess, and shorter than an NVMe controller's bring-up.
- A `Control.Rescan` call to each driver as a barrier, which was the choice made in the discussion: it is not needed, and it is not harmless. A rescan claims the next function the driver does not own (`m_owned`), and a claim re-points the block server at the new device (`set_device()`), so on a machine with two disks of one family the barrier would have moved the served disk from the first to the second. It also needs two manifest offers and a client in the component.
- Having init order the drivers before the volume manager: the ordering already holds, inside each driver.

**Reference**
None, this project's own design.

**Verification**
The premise was measured before it was used. With a temporary two-second busy-wait before the first rescan of `virtio-blk` and of `nvme` (in a worktree, never committed) and the loop still in, with its 5 ms deadline: one VG disk PASS, the shell finishing at 8.1 s instead of 5 s, the log showing `volume-manager: serving LV root`; two VG disks, both drivers delayed, PASS at 6.5 s with both PVs joined. With the loop deleted and the same delays: one VG disk PASS at 6.4 s, two VG disks PASS at 6.8 s. The delays were then removed, and the matrix of machine shapes on the final code: plain GPT disk with the full `boot_check` (dbg 48 passed and 5 skipped, rel 7/7, host tests 186, `ktest` 108 passed and 17 skipped), one VG disk, two VG disks and no disk PASS, the blank disk FAILS as the verifier demands. clang-tidy has nothing to say. Not covered: a disk hot-plugged after boot, which the one scan does not see, as the loop's 5 ms did not either.

**Deliberately not done**
- The `Control.Rescan` barrier, for the reasons above; if a driver is ever written to serve before it rescans, the barrier is where to start, with a call that claims nothing.
- The header comment's "resident": a scan that finds nothing makes the component return 0, and the comment says it waits.

**How it was found**
While discussing the deadline: the barrier was proposed because a route could read as empty before the driver's rescan, and the first probe, a late rescan under the old loop, passed with a deadline far shorter than the delay. The log showed the volume manager had waited in its connect.

**The user's prediction**
None.

**Three questions you should be able to answer**
- Who answers an Open of `ours.block.Block` in a driver, and what has run by the time it does?
- What does `NotFound` from a route mean for this component, and what would it have meant if the driver served before rescanning?
- Why would a `Control.Rescan` barrier have been wrong on a machine with two virtio disks?
