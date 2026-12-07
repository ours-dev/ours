# mm outstanding repairs

## 1. Nothing can ask for memory below 4 GiB

**Severity**
Low: no driver of this image needs it, and a virtio device is given 64-bit addresses.

**Symptom**
Latent, cannot be triggered today. `vmo_create_contiguous` and ordinary VMOs hand out frames from anywhere, so a device that can address only 32 bits may be given an address it cannot reach. The page allocator has no flag for a DMA zone (`Gaf` has no such bit).

**Cause**
The stub IOMMU translates nothing, so a device sees physical addresses, and no one has asked for a limit.

**Change**
A `Gaf` bit for the low zone, or an address limit on `vmo_create_contiguous`, when a device that needs it is added. The BTI is the place for the limit, since it is one device's identity.

**Reference**
None: Zircon's `pmm_alloc_contiguous()` (`kernel/vm/include/vm/pmm.h:83`) takes a page count and an alignment and has no address limit either.

**Acceptance**
A contiguous VMO made for a BTI with a 32-bit limit lies below 4 GiB, in a kernel test on a machine with memory above it (`MEM=3072`).
