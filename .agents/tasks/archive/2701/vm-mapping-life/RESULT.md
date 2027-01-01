# vm-mapping-life: a mapping is published whole, gives back what is unmapped, and takes its caching from its object

**Date**: 2027-01-01

## Delivered

T-0073, in the commit that carries this file. What changed and why: `docs/changes/270101/kernel-mm.md`.

## Verification

- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 395, no failures.
- On one CPU: 274 passed, 140 skipped, no failures. With the `numa` profile: kernel tests 410, no failures. The kernel under UBSan: 395, no failures.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail. With `mm_test_alloc_failure` on and the frame limit raised by hand: only the two tests of T-0089 fail, so a split or a map that runs out of memory leaves nothing behind.
- On the code before: 4 of the 5 tests of `VmMapping` fail. The fifth, a reservation that is widened, guards a fault in the first version of this change.
- The commit tests of `PageSource` 5 more times on 4 CPUs: no failures.

## Deviations from the design

- A change of a mapping takes the lock of the object's pages as well as its list lock. The first design took only the list lock, and an unmap could then return while another CPU still used an entry whose TLB invalidation was due.
- The ticket puts the trimming into `VmaSet`. It is in `VmMapping`, which owns the range; `VmaSet` recomputes its gaps after it.

## Found along the way

- A reservation has no object, and the first version of the widening fault read one. `VmMapping.AReservedEntryIsWidenedAsItWasCached` covers it.

## Not done

- The teardown of a sub-area alone, ahead of a mapping in it that is being filled, has no test: an unmap over it answers BadState, and only the end of the address space takes it away.
