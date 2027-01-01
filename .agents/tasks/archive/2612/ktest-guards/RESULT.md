# ktest-guards: a failed check counts from any thread, and a test takes back what it started

**Date**: 2026-12-31

## Delivered

T-0069, T-0062, T-0063 and T-0044, in the commit that carries this file. What changed and why: `docs/changes/261231/ktest.md`.

## Verification

- `./ours check`: clean.
- `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 365, no failures.
- On one CPU: 249 passed, 135 skipped, no failures. With the `numa` profile: 380, no failures.
- Host tests under ASan with UBSan, TSan and LSan: 255 each, no failures.
- The kernel under UBSan: dbg 53, rel 59, kernel tests 365, no failures.
- `DeadlinePi.*` on 2 CPUs: 50 of 50 runs.
- The trial: 162 ASSERTs made to fail in the files T-0062 names, 72 runs in two boots, 21 live threads throughout, every run ended.

## Deviations from the design

None from DESIGN.md. From the ticket: no `m_aborted`; one `ThreadGroup` and no `ScopedThread`; the fixture is in static storage, not on the stack or the heap.

## Found along the way

- T-0087: 17 more test files leave threads behind after an early return, and a heap test panics.
- T-0088: two tests fail whenever they run again in one boot.
- T-0044 was open, and is the flaky failure the trial kept meeting. Fixed here.

## Not done

- The guard takes back affinity, profile and knobs; not memory, handles or a CPU left offline.
- `override_stress` keeps its threads detached.
