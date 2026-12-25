# scheduler-accounting: lock-free observations, serialized mutations

**Date**: 2026-12-25

## Delivered
The accounting commit on `refactor/scheduler-family` based on `536f3ccb` moves all accesses to
the two totals into `RunQueue`. Each observation uses a relaxed atomic load. Writers still hold
the queue lock for the entire membership change. No duplicate counters, lock nesting or new
discipline behavior.

## Verification
The initial build rejected both old plain fields at the lock-free assertions. The assertions
pass with the atomic fields. This checks the storage contract, not a reproduced runtime race.
`Balancer.*` and `SchedStress.*` passed all six cases. The new test samples a remote CPU with
two pinned workers and checks the locked totals against actual membership before and after exit.

- `./ours test`: 206 host tests passed, 213 kernel tests passed, 40 skipped.
- `./ours test --out out/fair.x86`: 206 host tests passed, 236 kernel tests passed, 17 skipped.
- Both builds: debug shell 48 passed, 5 skipped; release 46 passed, 8 skipped. Zero failures.
- Clang-format and clang-tidy passed for all five C++ files. API comments checked.

## Deviations from the design
None

## Found along the way
None

## Not done
The two unlocked readings are intentionally not a coherent pair. No runtime race detector or
performance benchmark was run. The other class changes are separate; `Scheduler::Pi` stays.
