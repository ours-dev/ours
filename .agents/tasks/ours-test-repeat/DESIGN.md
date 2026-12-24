# ours-test-repeat: repeated runs and machine flags for `./ours test`

**Date**: 2026-12-24
**Status**: Accepted

## Problem
Agents repeated tests with shell loops around `kshell_run.py`, and shaped the
machine with environment variables that must be given to every command. A
four-node run also needs a kernel built with `mm_numa`, and without one it
passes and tests nothing.

## Goals and non-goals
`--repeat N` stops at the first failing run; the machine is given by flags.
`./ours ktest` and `./ours emu` do not change.

## Design
Both are flags of `boot_check.py`, which `./ours test` forwards to.

- The build is made once. Each run takes the build and QEMU slots and gives
  them back, so a long loop does not shut other sessions out.
- Each run writes over the logs, and the loop stops at the failure, so the
  logs left are the failing run's.
- A machine flag sets the `qemu_boot.py` variable of the same name in the
  process, which every boot inherits.
- `--numa` moves the default directory to `out/numa.x86` and configures it
  with `mm_numa=true`; a build with it off is a failure.

## Alternatives considered
- Loop in `tools/ours.py` around the whole script: builds and selects the
  tests every time.
- Hold the slots over all runs: one `--repeat 100` would block every session.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| A repeated run | (a) stop at the first failure; (b) run all and count | (a) | | (a), 2026-12-24 |

## Testing and verification
`scripts/test_boot_check.py`, with the build and QEMU faked; real runs.

## Open questions
- Whether a loop should also be able to run all N and count the failures.
