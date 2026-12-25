# scheduler-entry-points: remove Scheduler::Current

**Date**: 2026-12-25
**Status**: Implemented

## Request
Remove `Scheduler::Current`. Keep the caller's explicit current thread, the
`_thread` suffix, and per-CPU lookup as `current()` / `of(cpu)`. Do not change
Fair, Pi, or context-switch ordering.

## Decisions
None

## Steps
1. Replace `Scheduler::Current` with `current()` / `of(cpu)` and private
   scheduling entries. The identity check `Scheduler.CurrentAndOfAgreeWhenPinned`
   and a grep for `Scheduler::Current` fail until the nested class is gone.
   Verify with `./ours check` and both `./ours test` configurations, then commit.

## Files
- `kernel/include/ours/task/scheduler.hpp`: lookup, private entries, drop Current.
- `kernel/kernel/task/scheduler.cpp`: define the moved entries on Scheduler.
- `kernel/kernel/task/scheduler_pi.cpp`: move `num_profile_reschedules`.
- `kernel/kernel/task/thread.cpp`: Thread::Current calls the private entries.
- `kernel/kernel/task/{balancer,wait_queue_base,init,idle_thread}.cpp`: lookup.
- `kernel/kernel/time/timer_queue.cpp`: `on_preemption_deadline`.
- `kernel/include/ours/task/{run_queue,balancer}.hpp`: comments.
- `kernel/include/ours/time/timer_queue.hpp`: comment.
- `kernel/tests/scheduler_test_access.hpp`: wrap counters and the locked reschedule.
- `kernel/tests/*.cpp`: call sites and the identity check.
- `docs/api/kernel/include/ours/task/`: regenerate.

## Test plan
`Scheduler.CurrentAndOfAgreeWhenPinned`, Keep, WakePlace, ChainLockTransaction,
FairProfile, FairDebt, PiChain, Steal, Hotplug; `./ours check`; `./ours test`
and `./ours test --out out/fair.x86`. Expect no `Scheduler::Current` in kernel
sources and both images to boot.
