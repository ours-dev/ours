# vmo-decommit: VMO decommit, in the kernel and through vmo_op_range

**Date**: 2026-12-15

## Delivered
- `VmCowPages::decommit_locked()`, `VmObjectPaged::decommit()` and the `VmoDecommit.*` kernel tests, in `8ca522cf9`.
- The `vmo_op_range` system call with Decommit, its dispatcher method and the shell's `check_vmo_op_range()`, in the commit that follows it.

## Verification
- `ktest sel=VmoDecommit.*` passes 6 runs each at 4 and 8 CPUs, with and without lockdep, and `ktest all` passes 103 with 0 failed and 17 skipped.
- Four defects put into `decommit_locked()` one at a time were each caught at 4 and 8 CPUs.
- `boot_check`: see the commits for the lines.
- Not measured: the cost of freeing page by page under the lock.

## Deviations from the design
- `vmo_op_range` has four arguments, not the design's six; recorded in `docs/design/260923/userspace-interface.md` and in the Decisions table of DESIGN.md, to be confirmed.
- A decommit through a slice frees its window, which Zircon refuses; also in the Decisions table, to be confirmed.

## Found along the way
- The repair item for pinned pages now lists only the resize (`docs/repairs/261030/mm-pin.md`).

## Not done
- Commit and Zero of `vmo_op_range`.
- Resize (`vmo_set_size`), which is the next task: its open design issue is that `m_size` is `const` and read without a lock.
