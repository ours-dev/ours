# named-tests: `./ours test NAME...`

**Date**: 2026-12-24

## Delivered
`scripts/named_tests.py`, the `NAME` arguments of `boot_check.py`, and
`scripts/test_named_tests.py`, in the commit that adds this file.

## Verification
- The kernel names read from the symbols equal `ktest sel=list`: 250, none
  missing on either side. All 79 gtest programs list cases, 1417 in all.
- `./ours test 'Steal.*'`: 2 kernel tests, 15 s. A host label: 1 s. A wrong
  name: fails in 1 s and runs nothing.
- `./ours test`: both images boot, host tests 206 passed, ktest 210 passed,
  0 failed, 40 skipped. Every `scripts/test_*.py` passes.

## Deviations from the design
None

## Found along the way
None

## Not done
- 127 host programs have a `main` of their own and are named by label only.
- Death tests are not run by name; `ktest sel=death` runs them.
