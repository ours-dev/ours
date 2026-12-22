# kernel-mm outstanding repairs

## 1. The boot stack and the per-CPU interrupt stacks have no guard page

**Severity**
Low: no overflow of either has been seen; if one happens it corrupts the neighbouring data silently.

**Symptom**
Latent. Cannot be seen until code on one of these stacks uses more than 16 KiB.

**Cause**
Only a stack made by `mm::Stack::init()` keeps an unmapped page below it. The boot stack `init_first()` adopts (`KERNEL_STACK` in `start.S`, `.bss`) and the IST stacks (`InterruptStack` in `percpu.hpp`, arrays in per-CPU data) sit directly against other data.

**Change**
Not designed. Both live in statically laid out memory, so a guard needs the page below each unmapped after the fact, or the stacks moved into mappings of their own.

**Reference**
None, this project's own design.

**Acceptance**
A write below either stack faults.
