# host-gate: keeping agents' builds and boots from stalling the desktop

**Date**: 2026-12-23
**Status**: Accepted

## Problem
Many sessions build and boot at once. Each build ran ninja at its default of
17 jobs on a 15-core machine and each boot is a TCG QEMU of about one core,
with nothing shared between worktrees, and the desktop stuttered. Sampled
during the work: 12 and more `clang++` at once and a load average of 63 to 70.

## Goals and non-goals
The desktop stays responsive however many sessions verify; agents run the
commands they ran before. Not a goal: making one verification faster, or
limiting what is started by hand with ninja or `qemu-system-x86_64`.

## Design
`scripts/host_gate.py`: slots are `flock`ed files in one directory, one build
slot and `cpus // 4 + 1` QEMU slots (never under two). A slot is free when the
last descriptor closes, so there is no daemon and nothing to clean up. One
waiter at a time gathers slots, and nobody waits for one kind while holding
another. A waiting orchestrator takes its slot before it starts a deadline.

`scripts/emu_instances.py`: one locked file per emulator, written by
`qemu_boot.py`, through which every QEMU of the tree starts, and inherited by
QEMU. `./ours emu` (`scripts/emu.py`) lists, shows and stops them, after
Fuchsia's `ffx emu`; it replaces `run qemu`, `debug qemu` and `debug add-disk`.

Nothing runs at a lower scheduling class: the limits on how much runs at once
are what leaves cores for the desktop, at most 8 compiles and 4 QEMUs on 15.
The shared ccache's limit is 25G, from 10G, where it sat full.

## Alternatives considered
- A queueing daemon: state to keep and to recover, for what `flock` does.
- Gating only in the scripts that boot: misses `emu start --console`, one-off
  scripts and whatever is written next.
- The utility QoS class (`taskpolicy -c utility`), approved first: QEMU under
  it failed kernel tests, which time the guest, and a cached full build under
  it took 20 s against 12 s.
- `nice`, or `PRIO_DARWIN_BG`: the first barely moves QoS scheduling on macOS,
  the second confines the work to the efficiency cores.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Clamp QEMU as well as builds and host tests? | (a) builds and host tests only; (b) all three, as approved before measuring | (a): see Testing | | (a), 2026-12-23 |
| Lower the class of builds and host tests? | (a) no; (b) utility class | (a): 1.7 times the build time | | (a), 2026-12-23 |

## Testing and verification
`scripts/test_host_gate.py`, `scripts/test_emu.py`, `scripts/test_ours_cli.py`.

The utility class, measured with other sessions compiling (load 60 to 70):

| | QEMU clamped | normal priority |
|---|---|---|
| timing kernel tests, 3 runs each | 0 of 3 passed; 43 to 73 s | 3 of 3 passed; about 20 s |
| `./ours test` | 4 kernel tests failed; host tests 61.6 s | all passed; host tests 4.8 s |

A full build with every compile cached, load 14 to 21: 19 to 20 s in the class,
12 s outside it, with `-j8` or `-j17`. Not measured: what `-j8` costs a build
that misses the cache.

Cannot be verified yet: that the desktop stays smooth, which needs every
worktree to carry the gate.

## Open questions
None
