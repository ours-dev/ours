# pci outstanding repairs

## 3. `size_bar()` sizes an I/O BAR with I/O decoding on

**Severity**
Low: its one caller for I/O sizes only a BAR that has no base yet.

**Symptom**
Latent, not observed. It would be if a BAR that is already decoding were sized: for the length of the probe the device answers at the top of the port space.

**Cause**
The header of `system/lib/pci/include/pci/bar.hpp` says that the probe must be done with decoding off. `size_bar()` turns memory decoding off for a memory BAR, but its I/O path returns before that and leaves the command register alone.

**Change**
Turn both kinds of decoding off, once, before the first BAR is written, on both paths.

**Reference**
Linux `pci_read_bases()` (`drivers/pci/probe.c`) clears `PCI_COMMAND_DECODE_ENABLE`, memory and I/O, around the sizing of every BAR.

**Acceptance**
In the disassembly of `pci::size_bar` both paths write offset 4 before and after the BAR; the host tests of `//system/lib/pci` and `//system/lib/virtio` pass; a hot-plugged virtio disk still comes up.
