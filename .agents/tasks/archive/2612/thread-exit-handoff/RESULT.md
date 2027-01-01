# thread-exit-handoff: a thread is let go of by the switch off it, and a CPU changes state whole or not at all

**Date**: 2026-12-31

## Delivered

T-0070, T-0053, T-0054 and T-0065, in the commit that carries this file. What changed and why: `docs/changes/261231/kernel-task.md`.

## Verification

- `./ours check`: clean.
- `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 373, no failures.
- On one CPU: 254 passed, 138 skipped, no failures. With the `numa` profile: 388, no failures.
- The kernel under UBSan: dbg 53, rel 59, kernel tests 373, no failures.
- The touched suites 10 times on 4 CPUs, and 2000 rounds of joins: no failures.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail.
- With allocation failures on: the test of a failed `spawn()` passes, and fails with the old clean-up.
- With the second look at a Dpc's queue taken out: `Dpc.CancelMeetsATakeOver` panics.

## Deviations from the design

None from DESIGN.md. From the ticket: a Dpc names its queue by one atomic pointer, not by an atomic CPU and an atomic level; `release()` is the one way for a callback to part with its Dpc; a level's next worker is made before the stop.

## Found along the way

- T-0089: the build with allocation failures on does not compile, and two of its tests fail.
- T-0026 failed once in the NUMA profile. Alone it passes 15 of 15 on this kernel and on the one before.

## Not done

- No test makes the tick device itself refuse to start.
