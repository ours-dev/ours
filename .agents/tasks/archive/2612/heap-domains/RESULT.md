# heap-domains: one heap in the physmap, and vmalloc asked for by name

**Date**: 2026-12-31

## Delivered

T-0067 and T-0042, in the commit that carries this file. What changed and why: `docs/changes/261231/heap.md`.

## Verification

- `./ours check`: clean.
- `./ours test --all`: dbg 53 passed, rel 59, host tests 254, kernel tests 350, no failures.
- `./ours test --profile numa`: dbg 53, rel 59, kernel tests 171, no failures.
- `ktest sel=death filter=Heap.*`: writing past a vmalloc buffer ends in an unhandled page fault.
- Six programs at once, release kernel, 4 CPUs: 82.1% of small allocations take the fast path, 1.1% before. Costs by path are in the change record.

## Deviations from the design

None from DESIGN.md. From the ticket: a slab refill does not follow the thread's placement policy, because it did not before either and a CPU's slab serves all its threads. Blocks above 4096 bytes do follow it.

## Found along the way

`Gaf::Zero` did nothing for an object that had been used before (PMM-3 of the C++ design review), and a size class that could not be made at boot went unnoticed (PMM-4). Both are fixed here.

## Not done

- A block above 4096 bytes needs that many contiguous pages, which fragmented memory may not have; the caller gets null. Not measured.
- The sparse memmap takes its frames from the heap only for memory added after boot, and nothing adds any today; that path is compiled and not run.
