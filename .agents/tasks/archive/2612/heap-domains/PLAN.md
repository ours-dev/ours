# heap-domains: steps for T-0067 and T-0042

**Date**: 2026-12-31
**Status**: Implemented

## Request

Tickets T-0067 and T-0042. The scope ends at the heap and the callers that relied on the old routing.

## Decisions

None.

## Steps

One commit, since each step breaks a caller the next one mends.

1. `heap_test.cpp`, failing on the unchanged heap.
2. `kmalloc` passes the node through and serves whole blocks; `Role::Heap`.
3. `allocate_raw()`, and every `new` and `delete` on it, the aligned forms included.
4. `VmBuffer` and `heap::vmalloc()`; the 256-entry table, `vfree()` and the boot self-test go.
5. Callers: `cov`, the sparse memmap, `KernelMemoryResource`, the comments that name the routing.
6. Three counters in the object cache's slow path, and the measurement for T-0042.

## Files

See the change record, `docs/changes/261231/heap.md`.

## Test plan

`./ours check`; `./ours test --all`; the boots with `--numa 2`; `ktest sel=death filter=Heap.*`.
