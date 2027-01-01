# zone-stock: steps for T-0074

**Date**: 2027-01-01
**Status**: Implemented

## Request

Tickets T-0074, T-0055 and T-0056.

## Decisions

None beyond those of the design.

## Steps

One commit: the count, the wake and the role of a cached frame all meet in `PmZone`.

1. Tests that fail on the old code, for the reasons the tickets give.
2. `Role::PmmCache`, `with_stock()`, `FrameWaiters` below the zone. Check: the drain tests pass.
3. `alloc_cached()` and the drain of every CPU. Check: the admission tests pass.
4. `set_reclaim_signal()`, the reclaimer's drain. Check: no `MemoryReclaimer` in `pmm.cpp`.

## Files

See the change record, `docs/changes/270101/kernel-mm.md`.

## Test plan

`./ours check`; `./ours test --all`; one CPU; the NUMA profile; the kernel under UBSan; all kernel tests twice in one boot; `pmm.bench` on both trees.
