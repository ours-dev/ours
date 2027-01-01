# vec-raw-storage: a Vec holds the elements it has, and raw storage past them

**Date**: 2026-12-31

## Delivered

T-0068, in the commit that carries this file. What changed and why: `docs/changes/261231/ustl.md`.

## Verification

- `./ours check`: clean.
- `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 355, no failures.
- Host tests under ASan with UBSan, TSan and LSan: 255 each, no failures.
- The kernel under UBSan: dbg 53, rel 59, kernel tests 355, no failures.

## Deviations from the design

None from DESIGN.md. From the ticket: the allocator is an object with `try_allocate()` and `deallocate()`, the protocol the library's trees already had, and not a static `allocate()`.

## Found along the way

- T-0067 left `sampler_create` unable to serve its largest buffers. Fixed here, with a test.
- T-0081: reading the maps of a process with more than 43,690 of them answers NoMemory. Not fixed.
- T-0086: the `kernel-ubsan` profile does not run the kernel tests. Not fixed.

## Not done

- `try_resize()` zeroes trivial elements (`docs/repairs/261005/object.md` item 1).
- `kernel/lib/ktl/include/ktl/xarray.hpp` changed by one name and is compiled by nothing in the tree.
