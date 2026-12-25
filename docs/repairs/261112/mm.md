# mm outstanding repairs

## 2. CPU 0's provisional per-CPU unit is still rounded to a power of two

**Severity**
Low: boot memory, at most one unit's worth, held for the first few hundred milliseconds of boot.

**Symptom**
`CpuLocal::Mapper::replica_span()` rounds the provisional unit up to `2^k` pages, so a unit of `unit_size()` bytes can take nearly twice that from the boot allocator.

**Cause**
The rounding existed so that `CpuLocal::init()` could give the unit back with one `free_frames(replica, order)`. Since 2026-11-12 it gives it back with `adopt_frames()`, which takes any page range and cuts it into aligned blocks itself, so the rounding no longer buys anything. The comment on `replica_span()` says so.

**Change**
Size the provisional unit at `round_up(unit_size(), PAGE_SIZE)` and keep the alignment the physmap mapping wants. Measure first: the unit's size on the default and the four-node image, and whether the boot allocator's alignment for the span depends on the rounding (`init_early()` passes the span as both size and alignment).

**Reference**
None, this project's own design.

**Acceptance**
`verify` on both machines, and the boot log's reserved and free frame counts showing the unit's saving.
