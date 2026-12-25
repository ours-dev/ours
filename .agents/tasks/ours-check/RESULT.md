# ours-check: `./ours check`

**Date**: 2026-12-24

## Delivered
`scripts/check.py`, `scripts/test_check.py`, `ci.CHECKS`, the `check` command,
in the commit that adds this file.

## Verification
- A badly laid out and badly named function planted in a header and a source:
  format-cpp and tidy fail and name both, in 16 s with the rebuild.
- `--base HEAD~25`: 105 C++ files in 28 s; one not compiled by this build
  (`fair.cpp`).

## Deviations from the design
None

## Found along the way
The last 25 commits hold 25 clang-tidy findings, mostly missing trailing
return types in tests. Not fixed.

## Not done
The hook's and the scripts' messages still name the scripts; a later step.
