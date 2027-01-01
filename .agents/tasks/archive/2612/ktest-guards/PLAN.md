# ktest-guards: steps for T-0069

**Date**: 2026-12-31
**Status**: Implemented

## Request

Tickets T-0069, T-0062 and T-0063. T-0044, found open on the way, is the flaky failure of the same tests.

## Decisions

None.

## Steps

One commit: the tests cannot move before the framework, and the framework has no user without them.

1. Host and kernel tests that fail on the old framework.
2. `ActiveTest` from any thread; the verdict from its count; the fixture once per run.
3. `TestEnvironmentGuard` in the runner, `ScopedKnob`, `ThreadGroup`.
4. The files T-0062 and T-0063 name, moved onto them, and every private knob scope replaced.
5. A trial, not committed: each ASSERT of those files made to fail in turn, the live threads counted around every test.

## Files

See the change record, `docs/changes/261231/ktest.md`.

## Test plan

`./ours check`; `./ours test --all`; the host tests under ASan with UBSan, TSan and LSan; the NUMA profile; the kernel under UBSan; `ktest sel=all repeat=2`; `DeadlinePi.*` 50 times on 2 CPUs.
