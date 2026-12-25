# debugger-commands: the kernel commands repaired, and one command to use them

**Date**: 2026-12-24

## Delivered
- `cpus`, `kthread` and `nodes` read the run queue, the thread's placement and
  locks, and the node and zone tables as they are now. A field that cannot be
  read prints `?`.
- `./ours test` runs every command against the booted dbg image (`debugger`
  line).
- `./ours debug --break PLACE --run COMMAND`: boot, attach, stop, print, shut
  down.
- `--type LINE`: the same, after typing a line into the kernel shell.
- `./ours test` prints the `./ours debug` line under a failed kernel test or a
  panicked boot.

## Verification
- The check, before the repair: 28 problems.
- Every field of one thread and one run queue equal to lldb's own `p`.
- `./ours test`, and `--profile up` and `numa`: `debugger PASS` with 1, 4 and 8
  CPUs and 4 nodes.
- `./ours debug` by hand: at a breakpoint, at the end of the boot, a place never
  hit, a name that does not exist.
- `--type` by hand: `help`, `ktest sel=list`, a kernel test run, a panic with
  `--break vpanic` and without, the rel image refused.
- A check broken, a test made to panic and a boot made to panic, each for one
  run: the printed line, typed as it stood, stopped at the failure.

## Deviations from the design
None

## Found along the way
`--batch` lldb takes a script's process events: a script cannot wait for them.

## Not done
- `./ours ktest` run by hand prints no `look:` line.
- `lockup` reports are still not symbolised by any tool.
