# vec-raw-storage: steps for T-0068

**Date**: 2026-12-31
**Status**: Implemented

## Request

Ticket T-0068. The scope ends at `Vec`, the ring that kept its slots the same way, and their callers.

## Decisions

None.

## Steps

One commit, since the new names break every caller.

1. Host tests that count constructions and destructions, and the leak shown on the unchanged `Vec`.
2. `AllocatorFor`; `Vec` and `CircularBuffer` on raw storage; `ktl::Allocator` on `heap::allocate_raw()`.
3. Every caller moved to the `try_` names; comments and the skill's vocabulary with them.
4. The kernel suite `KtlVec`.
5. The sampler's records to `heap::vmalloc()`, which T-0067 left above what the heap serves.

## Files

See the change record, `docs/changes/261231/ustl.md`.

## Test plan

`./ours check`; `./ours test --all`; the host tests under ASan with UBSan, TSan and LSan; the kernel under UBSan.
