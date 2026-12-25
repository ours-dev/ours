# scheduler-entry-points: Scheduler::Current removed

**Date**: 2026-12-25

## Delivered
`Scheduler::current()` and `Scheduler::of(cpu)` look up the per-CPU slot.
`Thread::Current` prepares interrupt and preemption state and calls private
`preempt` / `reschedule` / `yield_thread` / `yield_to_thread`. Park sits next
to unpark. Counters and the chain-lock reschedule go through
`SchedulerTestAccess`. `Scheduler.CurrentAndOfAgreeWhenPinned` checks that
`current()` and `of(Cpu::id())` name the same object. Fair, Pi and
`fair.cpp`/`fair.hpp` are unchanged.

## Verification
No `Scheduler::Current` remains in kernel sources or generated API docs.
`./ours check` passed, including clang-tidy on 24 files. Focused tests
(identity, Keep, WakePlace, ChainLockTransaction, FairProfile, FairDebt,
Balancer, Steal, Hotplug, PiChain) passed. Both full runs: 206 host tests
passed and both QEMU images passed (debug 48 passed, 5 skipped; release 46
passed, 8 skipped). Round-robin passed 216 kernel tests with 40 skipped; Fair
passed 239 with 17 skipped. No failures.

## Deviations from the design
`current()` and `of()` are `inline` out of line because
`mm::CpuLocal::Current<Scheduler>` cannot be instantiated while `Scheduler`
is incomplete.

## Found along the way
None

## Not done
`drain_migrations` and attach/detach were not applied. Scheduling policy, PI
and context-switch ordering are unchanged.
