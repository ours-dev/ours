# scripts outstanding repairs

## 1. `./ours emu add-disk` cannot add a disk

**Severity**
Medium: the command fails every time, so hot-plug cannot be tried with the repository's own tools.

**Symptom**
`./ours emu add-disk --qmp <path> add <image> --bus rp0` ends with `qmp: blockdev-add answered Parameter 'node_name' is unexpected`.

**Cause**
`scripts/qemu_device.py` passes the arguments of `blockdev-add` as Python keywords, `node_name=` and `read_only=`. QMP spells them `node-name` and `read-only`, and a Python keyword cannot. The same file already gets `disable-legacy` right by passing a dictionary.

**Change**
Pass `**{"node-name": ..., "read-only": False}`.

**Reference**
None, this project's own script.

**Acceptance**
With `QMP=<path> ./ours emu start --console -- -device pcie-root-port,id=rp0,chassis=1,slot=1`, `add-disk` prints the new id, and `pci-rescan nvme` in the guest answers `a device was claimed`. The same two calls with the right names did, on 2026-12-23.
