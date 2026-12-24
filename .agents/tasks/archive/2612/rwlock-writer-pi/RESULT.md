# rwlock-writer-pi: the writer that holds an RwLock inherits its waiters' weight

**Date**: 2026-12-24

## Delivered
In the commit that adds this file:
- `sync::RwLock` waits in one `task::OwnedWaitQueue`, the writer that holds it owns the queue, and every release that wakes hands the lock over.
- `OwnedWaitQueue::INotifyRequeueHook::allow` answers `Take`, `Skip` or `Stop` for a waiter, which carries its `WaitMode`.
- A wake of an owned queue asks each other CPU to reschedule once, after all its threads are queued.
- `rwlock.bench`, and `docs/repairs/261214/kernel-sync.md` item 1 closed.

## Verification
- `kernel/tests/rwlock_pi_test.cpp`: the tests of inheritance and hand-off failed on the old lock and pass.
- `PiWake.AWakeOfSeveralThreadsAsksTheirCpuOnce` failed before the change to the wake and passes.
- `./ours test`: both images, host tests and `ktest sel=all` pass; `RwLockPi` and `RwLockStress` also on 1, 2 and 8 CPUs (before the change to the wake).
- `rwlock.bench`, three boots, predictions written first: `docs/perf/261223/rwlock-writer-pi.md`. The high thread's wait goes from 592 and 1094 ms to 120 to 137 ms.
- Not measured: cache-line costs on hardware; a hold shorter than a wake.

## Deviations from the design
None in the lock. The design did not say how the wake asks for reschedules; the benchmark found it.

## Found along the way
The model behind the predictions said a woken thread does not preempt. `Scheduler::reschedule_mask()` asks the CPU to pick again for any wake, so a writer can be switched out at the end of `release()`. Recorded in the report; no change.

## Not done
- Readers that hold the lock are not boosted (a non-goal).
