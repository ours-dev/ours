# zone-stock: a zone's per-CPU caches are part of its stock

**Date**: 2027-01-01

## Delivered

T-0074, T-0055 and T-0056, in the commit that carries this file. What changed and why: `docs/changes/270101/kernel-mm.md`.

## Verification

- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 400, no failures.
- On one CPU: 278 passed, 142 skipped, no failures. With the `numa` profile: kernel tests 416, no failures.
- The kernel under UBSan: 400, no failures in the second run. The first had one, `FairRequest.AThreadAsksForAPeriodUnlessToldOtherwise`, which is T-0026.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail.
- On the code before: all four of the tests that it can build fail. They are the two at Low, the waiting request with the gate open, and the return over Low.
- `pmm.bench` in the debug image, on an emulator: an order-0 pair takes 13% longer, and the other cases 3% to 19%. Without the check of `Gaf::CanBlock`, which only the debug image has, it is 9%, and -2% to 9%. The release image was not timed, since it has no kernel shell. Its `PmZone::alloc_frames()` and `free_frames()` have no locked instruction in them, where they had six.

## Deviations from the design

- The ticket asks for a counter of cached frames on the zone, written on refills and drains. The caches are added up instead (D1): between refills that counter would be wrong.
- The first design drained the caches before it took the node's marks, and only on CPUs that said they held frames. A frame on its way into a cache could then be missed, with nobody woken for it. The marks are taken first, and every CPU is asked.

## Found along the way

- `Heap.ZeroedMeansZeroedForAUsedObjectToo` allocated with `ALLOC_KERNEL` with interrupts off. It uses `ALLOC_ATOMIC`, and the PMM asserts the rule.
- `ZoneTrial` in the tests drained the buddy alone and called the zone short. It empties the caches too.

## Not done

- The race between a free that fills a cache and a zone that falls to its floor has no test of its own: nothing holds a CPU between the two.
