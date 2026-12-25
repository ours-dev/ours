# ours-out: `./ours out` lists and deletes build directories

**Date**: 2026-12-24

## Delivered
`./ours out [--all]` and `./ours out rm` (`tools/ours/build/outdirs.py`), as in
DESIGN.md.

## Verification
- `tests/test_outdirs.py`, 9 cases on throwaway trees.
- On this machine: 170 build directories, 110.9 GB, listed in 8 s; dry runs
  give 37.5 GB at 14 days and 42.2 GB at 7. Two directories showed as in use.
- Then, with the user's yes, `rm --older-than 14 --yes`: 83 directories, 37.5 GB,
  deleted; free space went from 182.1 to 219.6 GB and no 14-day one was left.

## Deviations from the design
None

## Found along the way
`eval-fair/out/measure` holds 27.9 GB of measurement output, which the command
leaves alone.

## Not done
- A directory between the end of a build and the start of its emulator is not
  seen as in use. Names and ages are still listed before anything is deleted.
