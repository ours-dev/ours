# scheduler-accounting: safe observations of runnable count and weight

**Date**: 2026-12-25
**Status**: Accepted

## Problem
`Balancer` samples other CPUs and `IdleThread` tests for work without taking the queue lock. The
lock serializes writers but does not protect those plain reads. A stale estimate is allowed; a
C++ data race is not.

## Goals and non-goals
Keep one count and one weight per CPU. Preserve the public queries, placement policy, idle wake
protocol and all discipline and inheritance behavior. No changes to `Scheduler::Pi` or Fair.

## Design
`RunQueue` owns two always-lock-free atomic values. The queue lock still serializes mutations,
with interrupts disabled. Relaxed operations suffice because neither value publishes any other
memory. Independent observations are not a snapshot. The lock gives exact accounting, including
the running competitor but not the idle thread.

| State or operation | Locked view | Unlocked view |
|---|---|---|
| Initialization before use | Both zero | No reader before publication |
| Successful enqueue or dequeue | Add or subtract one and its weight | Each value may be stale |
| Refused or delayed operation | Neither changes | No update from this operation |
| Save and restore | Remove old weight, add new, same final count | Intermediate values allowed |
| Migration | Each queue accounts its own half | No cross-queue snapshot |
| CPU offline or back online | Retain any pinned work | Active mask still decides placement |

Timeline: CPU A takes its queue lock, changes membership, stores count and weight and unlocks.
CPU B may sample between stores. Before pulling, `Scheduler::pull_queued()` locks A and rechecks
both values and eligibility. No second run queue lock is taken. No allocation or new failure path.

## Alternatives considered
Zircon's `Scheduler::GetRunnableTasks()` and `GetTotalWeight()` take the queue lock. Here a scan
may already hold a different queue lock. Separate published copies would duplicate bookkeeping.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| Observations | Lock each read or use atomic hints | Atomic hints, locked mutations | None | Atomic hints, 2026-12-25 |

## Testing and verification
Require lock-free atomic storage at compile time. Compare locked totals against queue membership
and check remote observations with pinned work. Run both disciplines in QEMU and check C++ changes.

## Open questions
None
