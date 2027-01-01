# thread-exit-handoff: steps for T-0070

**Date**: 2026-12-31
**Status**: Implemented

## Request

Tickets T-0070, T-0053, T-0054 and T-0065.

## Decisions

None.

## Steps

One commit: the workers cannot be joined before the exit leaves the Dpc, and the Dpc cannot be Running before its callback stops freeing it.

1. Tests that fail on the old code: destructions counted, a running Dpc cancelled, a stop that times out.
2. The exit, moved into the switch.
3. The Dpc's states, `cancel_sync()`, `release()`, the queue as one pointer, the workers joined.
4. The hooks' `Status` and the way back.
5. Tests of what did not exist before: `cancel_sync()`, `release()`, a hook that fails, `cancel()` against `take_over_from()`.

## Files

See the change record, `docs/changes/261231/kernel-task.md`.

## Test plan

`./ours check`; `./ours test --all`; one CPU; the NUMA profile; the kernel under UBSan; the touched suites 10 times; a build with allocation failures for the spawn test; the second look at a Dpc's queue taken out, to see the race test fail.
