# kernel-sync changes

## A wait queue orders its waiters by the time they parked and their weight, and a changed weight moves a parked waiter (2026-12-18)

**Files**
- `kernel/include/ours/task/wait_queue_base.hpp`, `kernel/kernel/task/wait_queue_base.cpp` — `WaiterState::QueueKey` is `(finish, seq)`, with `finish = arrived + to_virtual_time(scheduling_period(), weight)`, and the waiter keeps the time it parked (`m_arrived`); `WaitQueueBase::requeue_waiter_locked()` replaces `update_parked_thread_effective_profile()`
- `kernel/kernel/task/scheduler_pi.cpp` — `Scheduler::Pi::common()` puts a parked target back in its wait queue
- `kernel/kernel/task/owned_wait_queue.cpp` — `override_thread_base_profile()` takes the PI chain for any thread parked in a queue, a plain one's too
- `kernel/include/ours/task/scheduler_state.hpp` — the comment of `virtual_deadline()`, which a wait queue no longer reads
- `kernel/tests/wait_queue_key_test.cpp`, `kernel/tests/BUILD.gn` — `WaitKey.*`
- `docs/repairs/261023/kernel-task.md` — item 2 deleted, fixed
- `.agents/tasks/pi-interface/DESIGN.md` — the design

**Symptom**
A waiter whose weight changed while it was parked kept its place in the wait queue. A thread that holds a mutex and waits in a queue with others waiting, the case priority inheritance exists for, was woken in the order it would have been without the heavy thread waiting for its mutex: it was served after every waiter that parked before it, each time for the length of their critical sections.

**Cause**
The key a queue ordered by was the virtual deadline the thread had when it was last enqueued in a run queue (`WaitQueueBase::enqueue_waiter_locked()` copied `virtual_deadline()`, which is `m_fair.vdeadline`). Fair writes it when it places a thread, from the thread's virtual runtime and its weight at that moment, and nothing writes it while the thread is parked, so a weight changed by an override or by inheritance did not change it, and the re-key that existed, `update_parked_thread_effective_profile()`, took the node out and put it back where it was. It was also Fair's own number: round-robin never writes it and every key was zero, and a discipline added later would have had to write it too. Nothing called the re-key anyway, and it took the queue's lock that the caller of `Pi::common()` already held (`docs/repairs/261023/kernel-task.md` item 2).

**Change**
The key is in a unit every discipline shares, built from what every thread has: the time it parked, kept in its `WaiterState`, and its effective weight:

```cpp
// before: waiter.m_queue_key.vdeadline = thread->scheduler_state().virtual_deadline();
waiter.m_arrived = to_sched_time(time::SteadyClock::now());
waiter.m_queue_key.finish = finish_of(waiter.m_arrived, thread->scheduler_state().weight());

auto finish_of(SchedTime const arrived, Weight const weight) -> SchedTime {
    return arrived + to_virtual_time(scheduling_period(), weight);
}
```

`to_virtual_time()` is `scheduler_common.hpp`'s, real time divided by weight anchored at `MID_WEIGHT`, the helper Fair places a thread with.
- Equal weights give arrival order. A heavier waiter's key is earlier by the difference of the two periods, and that is bounded: the heaviest and the lightest thread are about 21 times above and below `MID_WEIGHT`, so a waiter can be passed by later arrivals for at most about 21 `P`, 1.3 s for a 64 ms period.
- `requeue_waiter_locked()` takes the waiter out of the tree, computes `finish` again from the stored `m_arrived` and the new weight, and puts it in again with the same arrival number. `Pi::common()` calls it for a parked target, under the queue's lock, which the PI chain walk holds.
- `override_thread_base_profile()` takes the chain, which ends at a plain queue, for any thread parked in a queue and not only for one that has added its weight to an owned queue: it had no hold on a plain queue's lock for the re-key. `passes_on` still says whether the change travels on.
- No discipline code: the key reads `to_virtual_time()`, `scheduling_period()` and the thread's effective weight. A discipline whose order differs gets an optional `Schedule` method with a default, the way `profile_changed_preempt()` has, when one exists; none needs it now.

Rejected: a strict order by weight (no discipline code, but a light waiter starves while heavier ones keep parking, and `WaitKey.AHeavierWaiterDoesNotPassOneThatArrivedLongBefore` fails), and the Fair virtual deadline recomputed (every discipline would implement it, and it reads `fair.cpp`'s formula).

**Reference**
Linux `rt_mutex_adjust_prio_chain()` (`kernel/locking/rtmutex.c`): `rt_mutex_dequeue()`, `waiter_update_prio()`, `rt_mutex_enqueue()` re-key a blocked waiter from the task's current priority, which every scheduling class maps to one number (`__normal_prio()` in `kernel/sched/syscalls.c`), and non-real-time tasks are all `DEFAULT_PRIO`, so FIFO. Zircon `WaitQueueBase::UpdateBlockedThreadEffectiveProfile()` (`zircon/kernel/kernel/wait.cc`): remove, recompute, insert, whose key is a stored `finish_time` and so does not follow a fair thread's weight. The key here is this project's own: arrival time and `to_virtual_time()`, the bounded form of an order by weight.

**Verification**
- Build: `out/pi` and `out/pi-fair` build with no warning.
- `WaitKey.*` before the change: 2 of 4 failed (`ABaseProfileOverrideMovesAParkedWaiterAhead`, `AnInheritedWeightMovesAParkedOwnerAhead`); after it, 4 of 4 pass.
- `SMP=4 python3 scripts/kshell_run.py --out out/pi 'ktest sel=WaitKey.*:WaitQueue.*:RrPlace.*:PiResched.*:PiWake.*:MutexPi.*:PiPropagate.*:OverrideStress.*:PiChain.*:PiPark.*:MutexStress.*'` ran 32 and passed 32; on `out/pi-fair`, 32 ran, 30 passed and 2 skipped (the round-robin ones).
- Mutations, each restored byte for byte: with no `requeue_waiter_locked()` call, the two tests that change a parked waiter's weight fail; with a strict order by weight in place of the key, `AHeavierWaiterDoesNotPassOneThatArrivedLongBefore` fails.
- `boot_check`: see the commit.
- Not measured: what the re-key saves (k times the critical section c for a waiter passed by k others) or costs (a tree erase and insert for each parked thread a propagation reaches). The `inversion.bench` case in the design is for that.

**Deliberately not done**
- **The gain is not measured.** The design's bench case, a high thread waiting for a lock whose holder is parked behind k waiters, is not written; the key is the user's call from the argument, and the numbers are for the next stage of `docs/perf/261215/priority-inversion.md`.
- **`P` and the key under round-robin** are the scheduling period and the same key, the user's confirmation of 2026-12-18; a measurement can move `P`.
- **A discipline's own order**, the optional `Schedule` method: nothing needs it.

**How it was found**
By reading what a re-key of a parked waiter would do once the PI entries called it: the key was a field Fair writes when it places a thread, so putting the waiter back changed nothing. Linux and Zircon were read for how a key is made independent of the discipline.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why does a heavier waiter that parks 200 ms after another not pass it, and what would a key of the weight alone do to it?
- Why does `override_thread_base_profile()` take the chain for a thread parked in a plain queue, which nothing is inherited through?
- Which part of the key is stored and which is computed again when the weight changes, and why not store the key alone?
