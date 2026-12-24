# pci outstanding repairs

## 2. Changing the command register writes the status register too

**Severity**
Low: it loses error bits that nothing here reads.

**Symptom**
Latent, not observed. A function's recorded errors (master abort, target abort, parity) are gone once a driver has enabled it.

**Cause**
The 32-bit register at offset 4 is two: command in the low half, status in the high half. The error bits of status are cleared by writing 1 to them. `enable_function()` and `size_bar()` (`system/lib/pci/include/pci/bar.hpp`) and `enable_bridge()` (`system/lib/pci/include/pci/bridge.hpp`) read all 32 bits, change a command bit and write all 32 back, so every error bit that was set is written as 1 and cleared.

**Change**
Give `pci::Config` a `write16()`, one line over `register_at<u16>()`, and use `read16()` and `write16()` for the command register.

**Reference**
Linux `pci_read_bases()` (`drivers/pci/probe.c`) and `pci_enable_resources()` (`drivers/pci/setup-res.c`): `pci_read_config_word()` and `pci_write_config_word()` on `PCI_COMMAND`.

**Acceptance**
In the disassembly of `pci::size_bar` the writes at offset 4 are `movw`; the host tests of `//system/lib/pci`, `//system/lib/nvme` and `//system/lib/virtio` pass; a hot-plugged disk still comes up.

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
