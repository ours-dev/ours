# vm-mapping-life: steps for T-0073

**Date**: 2027-01-01
**Status**: Implemented

## Request

Ticket T-0073, and item 1 of `docs/repairs/261004/mm.md`.

## Decisions

None.

## Steps

One commit: the lock, the state and the object's interface all meet in `VmMapping`.

1. Tests that fail on the old code: the cache attribute over `protect()` and a fault, a prefix, a suffix and a hole that are mapped again, a commit that waits for its source.
2. `ProtectionRanges`: cut the window, copy a part. The B-tree: recompute the gaps after an element changed in place.
3. `VmObject` and its two kinds, the list lock, `CachePolicy`.
4. `VmMapping` and `VmArea`: publishing, trimming, splitting, retiring.
5. Callers, tests and benchmarks.

## Files

See the change record, `docs/changes/270101/kernel-mm.md`.

## Test plan

`./ours check`; `./ours test --all`; one CPU; the NUMA profile; the kernel under UBSan; all kernel tests twice in one boot; the allocation-failure checks as far as T-0089 lets them build.
