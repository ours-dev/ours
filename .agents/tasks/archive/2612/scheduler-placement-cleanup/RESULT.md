# scheduler-placement-cleanup: one wake path and one migration destination path

**Date**: 2026-12-25

## Delivered
`fc4dcc34` shares placement between the two wake overloads and migration
completion between four paths. Affinity enforcement is private. Removed two
unused methods, a post-switch clock read and the migration dequeue argument.
Added `WakePlace.BatchChecksAffinityForEachThread`. Scheduler::Pi and the
discipline implementations are unchanged.

## Verification
The interface checks failed on `6548fa4d` and passed after the change.
All three WakePlace tests passed before the refactor. Afterwards all 11 focused
tests passed on each scheduler. In both full runs, 206 host tests passed and both
QEMU images passed (debug 48 passed, 5 skipped; release 46 passed, 8 skipped).
Round-robin passed 215 kernel tests with 40 skipped; Fair passed 238 with 17
skipped. No failures. `./ours check` passed, including clang-tidy on five files.

## Deviations from the design
None

## Found along the way
None

## Not done
No change to scheduling policy, PI or the wake and migration locking protocols.
Interleavings were not exhaustively explored.
