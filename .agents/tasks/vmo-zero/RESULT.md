# vmo-zero: vmo_op_range(Zero) is built

**Date**: 2026-12-21

## Delivered

`VmObject::zero()`, `VmObjectPaged::zero()`, `VmCowPages::zero_pages_locked()`
and `zero_in_page_locked()`, and `VmoOp::Zero` routed to them. Not committed.

## Verification

- `kernel/tests/vmo_zero_test.cpp`: 12 tests. The first 11 failed against the
  `NotSupported` default before the code was written.
- `VmoCowStress` now zeroes runs among its clones, and passes.
- `pager_test.cpp`: a source-backed VMO answers `NotSupported`.
- `boot_check.py`: both images boot, host tests 198/0, ktest 163/0 with 28
  skipped.
- clang-tidy: nothing on changed lines.
- Not verified: the `OutOfMem` paths, which no test forces, and the physical
  VMO's `NotSupported`, which is the base class's default.

## Deviations from the design

None in behaviour. One helper the design did not name,
`VmCowPages::zero_slot_locked()`, and a test for a pinned page of a clone.

## Found along the way

`docs/changes/261002/launch.md` copies a partial page because there was no
zeroing operation; the loader could now clone and zero instead.

## Not done

`Commit`; `Zero` on a source-backed VMO.
