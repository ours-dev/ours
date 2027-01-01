# resched-request: steps for T-0071

**Date**: 2026-12-31
**Status**: Implemented

## Request

Ticket T-0071.

## Decisions

None.

## Steps

One commit: the request cannot leave the thread before every place that set it there has moved.

1. Tests that fail on the old code: a wake by `signal()` and `post()`, `notify_all()` over several waiters, a slice ended from another CPU, an extension that runs out and one that is cancelled.
2. `RescheduleRequest`, and `PreemptionState` without the request.
3. The scheduler, the interrupt's end and the return to user mode.
4. `notify_one_with()` and `notify_all_with()`, and everyone who used `lock_for_notify_*`.
5. The assertions, and the callers they find.

## Files

See the change record, `docs/changes/261231/kernel-task.md`.

## Test plan

`./ours check`; `./ours test --all`; one CPU; the NUMA profile; the kernel under UBSan; the touched suites 10 times; every kernel test twice in one boot.
