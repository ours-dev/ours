# thread-life: steps for T-0072

**Date**: 2026-12-31
**Status**: Implemented

## Request

Ticket T-0072.

## Decisions

None.

## Steps

One commit: the states, the exit and the callbacks all change `Thread`, and every caller moves with them.

1. Tests that fail on the old code: the idle threads' stacks, the boot thread, a kill and a suspend ahead of the start, an exit that owns queues, a race of `assign_owner()` with an exit, the samples of an idle CPU.
2. `UserThreadCallbacks`, the slots, and the object layer on top of them.
3. The states and who writes them; the kill and the suspend ahead of the start.
4. The exit and the refusal of an exiting owner.
5. The boot CPU's hand-over.
6. Callers that worked around the old rules: the thread group of `ktest`, the tests that started a thread to end it.

## Files

See the change record, `docs/changes/270101/kernel-task.md`.

## Test plan

`./ours check`; `./ours test --all`; one CPU; the NUMA profile; the kernel under UBSan; all kernel tests twice in one boot; the touched suites 10 times.
