# scheduler-placement-cleanup: share placement without conflating wake and migration

**Date**: 2026-12-25
**Status**: Accepted

## Problem
Single and batch wakes select and lock a destination separately. Four paths repeat the
same destination selection for a thread already removed from a source queue. The
public migration entry point only serves affinity changes.

## Goals and non-goals
Reduce Scheduler's interface and preserve the lock, placement and notification contracts.
No change to Scheduler::Pi, Fair, balancing policy, the discipline interface or queue layout.

## Design
The existing protocols remain distinct, as in Linux `try_to_wake_up()` and
`move_queued_task()`. The ordering here is specific to ours:

1. Wake: the caller holds the thread PI lock (the batch acquires it per item).
   Wait for the previous CPU to leave its stack. Try ThisCpu or the balancer, then
   revalidate under the destination lock. Initial, suspended, parked or sleeping
   becomes ready. Enqueue with WakeUp, collect reschedule targets, then invoke
   the wake callback. Return the actual CPU for a single wake.
2. Affinity: leave a non-runnable thread alone. For an allowed queued thread keep
   the idle-CPU hint. For an excluded queued thread wait until off CPU, detach
   under the source lock and release it. For an excluded running thread request
   rescheduling and finish the move only after the switch releases its stack.
3. Migration: only a Migrating thread may arrive. Choose and lock a destination
   after releasing the source. Enqueue with Migrated and collect reschedule targets
   without a wake callback. CPU deactivation and redirected pulls use this same
   path. A successful direct pull retains one destination lock for its entire batch.
4. Both paths retry an inactive destination if another allowed CPU is active.
   Otherwise the thread waits on its selected CPU. No discipline rejects enqueue.
   Accumulate CPU masks under the destination lock; request rescheduling after
   unlocking, once per batch. Do not read the run queue clock after a switch.

## Alternatives considered
One generic arrival routine would have to distinguish whether a PI lock, a wait
for the stack, a Ready transition and a wake callback were required. Keep separate
operations and share only the existing destination guard and notification logic.

## Decisions
None

## Testing and verification
Check the narrower interface, mixed-affinity batch wake-up, queued and running
affinity changes, placement and stealing. Run both complete scheduler configurations.

## Open questions
None
