# scheduler-entry-points: separate caller preparation from CPU selection

**Date**: 2026-12-25
**Status**: Accepted

## Problem
Scheduler::Current exposes both a way to look up a remote scheduler and the
unchecked local scheduling entries. A caller can skip Thread::Current's checks.

## Goals and non-goals
Remove Scheduler::Current. Keep the caller's explicit current thread, the
`_thread` suffix on thread operations and the existing per-CPU storage. Do not
change scheduling policy, the PI algorithm, Fair, or context switch ordering.

## Design
`Scheduler::current()` selects the caller's CPU; `Scheduler::of(cpu)` selects
an explicit CPU. Both use the same `mm::CpuLocal::Current<Scheduler>` slot.
Like Linux `this_rq()` and `cpu_rq(cpu)`, the lookup alone neither locks the
queue nor prevents the caller from migrating.

1. A caller enters through Thread::Current. Its ordinary reschedule records a
   pending request if interrupts or preemption are already disabled.
2. Otherwise Thread::Current establishes the required interrupt and preemption
   state and passes the thread it already has to a private static Scheduler
   entry. The suspend and exit paths retain their unconditional entry.
3. Scheduler obtains its local instance and checks that the supplied thread is
   running there. A directed yield still refuses an invalid destination without
   scheduling. A park still requires the waiter's PI lock. The remaining queue
   lock and switch protocol is unchanged.
4. Boot and hotplug retain distinct operations. A remote lookup always uses an
   explicit CPU, including during initialization. Balancer and Thread retain
   their own Current types.

## Alternatives considered
Leaving public forwarding methods would keep the guard bypass. Re-reading
Thread::Current in Scheduler duplicates the lookup and loses the explicit lock
expression on park. The transaction test uses the existing scheduler test friend
because deferring its request would skip the path under test.

## Decisions
None

## Testing and verification
Compile-time interface checks, a pinned CPU identity check, focused scheduling
tests and both full QEMU configurations. Ensure no old entry survives in kernel
sources or generated API docs.

## Open questions
None
