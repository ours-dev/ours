# vmo-resize: VMO resize, in the kernel and through vmo_set_size

**Date**: 2026-12-15

## Delivered
- `VmCowPages::resize_locked()`, `VmObjectPaged::resize()`, the atomic `m_size`, and the `VmoResize.*` kernel tests, in `a113906df`; a fix to the decommit stress test's entry reads that it showed was needed, in `3d60c0580`.
- `vmo_set_size`, `vmo_create(Resizable)` and the shell's `check_vmo_set_size()`, in the commit that follows them.

## Verification
- `ktest sel=VmoResize.*` passes 6 runs each at 4 and 8 CPUs, with and without lockdep, and `ktest all` passes 107 with 0 failed and 17 skipped.
- Six defects put into the resize one at a time were each caught at 4 and 8 CPUs.
- `boot_check`: see the commits for the lines.
- Not measured: what a resize costs, and whether a mapping that reaches into a cut tail matters in practice.

## Deviations from the design
- None.

## Found along the way
- Reading a frame through the physical map races with a concurrent free, so the stress tests judged an entry that was gone and a frame that was reused as a failure. `VmoDecommit.NoEntryOutlivesAFrameWhileOtherCpusFault` had the same window and never hit it. Both now read the entry again afterwards.

## Not done
- A resizable child, and a child or slice of a resizable VMO.
- Refusing a shrink while a mapping reaches into the tail; the decision is recorded in DESIGN.md as taken as recommended, to be confirmed.
- `vma_map`'s `RequireNonResizable`, which is still NotSupported.
