# scripts changes

## `./ours emu add-disk` adds disks (2026-12-23)

**Files**
- `scripts/qemu_device.py` — `blockdev-add` gets the argument names QMP has; an id is free if no block node has it; `list` prints the id of a hot-plugged disk
- `scripts/test_qemu_device.py` — new, runs `./ours emu add-disk` against a real QEMU
- `docs/repairs/261223/scripts.md` — its one item is fixed, and the file is gone

**Symptom**
Every `add` ended with `qmp: blockdev-add answered Parameter 'node_name' is unexpected`. With that repaired, the second one ended with `Duplicate nodes with node-name='node-ours-hot0'`, and so did a repeat after an `add` that was refused.

**Cause**
Two mistakes, the first hiding the second.

The arguments were passed as Python keywords, `node_name=` and `read_only=`. QMP spells them `node-name` and `read-only`, which no Python keyword can be, and QEMU refuses a name it does not know.

The next free id was looked up in the `device` field of `query-block`. That field holds the name a `-drive` option gives. A disk made with `blockdev-add` has none and the field is empty, so no hot-plugged disk was ever seen and the answer was always `ours-hot0`. `list` printed the same empty field.

**Change**

```python
# before
held = {drive.get("device", "") for drive in qmp.command("query-block")}
qmp.command("blockdev-add", node_name=f"node-{identifier}", ..., read_only=False)
# after
held = {node["node-name"][len(NODE):] for node in qmp.command("query-named-block-nodes")}
qmp.command("blockdev-add", ..., **{"node-name": NODE + identifier, "read-only": False})
```

The ids come from the block nodes, not from the disks, because the node's name is what must be free. An `add` without `--bus` makes its node, is then refused the device, and leaves a node that no disk shows.

Rejected: turning every `_` into `-` in `Qmp.command()`. Some arguments do have an underscore, `max_ioqpairs` of the `nvme` device among them.

**Reference**
None, this project's own script. The names are in QEMU's QMP reference, `blockdev-add`, `query-block` and `query-named-block-nodes`.

**Verification**
- `scripts/test_qemu_device.py`: both tests fail before the change, both still fail with only the names repaired, both pass after it, in 0.4 s. They start the prebuilt QEMU held before its first instruction, and are skipped where there is none.
- All script tests: 326 passed.
- On the rel image with two empty root ports, through `./ours emu add-disk`: an NVMe disk as `ours-hot0` and a virtio disk as `ours-hot1`. `pci-rescan` claimed each, they were published as `block/000` and `block/001`, and `add-disk list` names both.

**Deliberately not done**
- Removing the node that a refused `add` leaves. It holds no lock on the file, and the next `add` takes another number.
- `del`. It asks the guest's ACPI, which this guest does not answer, as the script says.

**How it was found**
While checking that a hot-plugged disk still came up after the change to `pci::Config` (`pci.md`, same day). The second mistake showed only once the first was repaired and the test went on to its second disk.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does `query-block` not name a disk that `blockdev-add` made?
2. Why is the free id looked up among the nodes and not among the disks?
3. Why would a stand-in for QEMU not have caught the first mistake?
