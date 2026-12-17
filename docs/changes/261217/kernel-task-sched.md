# kernel-task-sched changes

## Under round-robin, a thread placed again keeps its place in the queue (2026-12-17)

**Files**
- `kernel/include/ours/task/scheduler_state.hpp` — `RrState`, a thread's stamp of arrival in its CPU's FIFO, held as `SchedulerState::m_rr`; `RrRunQueue` is a friend
- `kernel/include/ours/task/rr_run_queue.hpp`, `kernel/kernel/task/rr.cpp` — `RrRunQueue::enqueue()` stamps a thread as it joins the back; the new `RrRunQueue::restore()` puts a thread back between the stamps around its own; `RoundRobin::enqueue_thread()` restores on `EnqueueOptions::Restore`
- `kernel/include/ours/task/scheduler.hpp` — `SchedulerTestAccess` is a friend of `Scheduler`, with `Scheduler::thread_of()` for it
- `kernel/tests/rr_place_test.cpp`, `kernel/tests/BUILD.gn` — `RrPlace.ARePlacedThreadKeepsItsPlace` and `RrPlace.APickThatWaitsKeepsThePickedThreadFirst`
- `docs/repairs/261216/kernel-task-sched.md` — item 4, the same pair under Fair, for the user
- `.agents/skills/kernel-design/references/task.md` — the rule

**Symptom**
Under round-robin, the default discipline, a waiting thread that the scheduler took out of its CPU's queue and put back went to the back of the FIFO, behind every thread that waited. That happens in two places:
- **A change of the thread's profile** (`Scheduler::on_thread_profile_changed()`). Priority inheritance makes one each time it lends a waiter's weight to the owner of a `Mutex`. So a waiting owner that was boosted waited longer for having been boosted: with three other threads in the queue, up to three more slices of 64 ms.
- **A reschedule that picked a thread whose PI lock was held** (`Scheduler::pick_and_lock_next_thread()`). The reschedule takes the thread out and lets go of the run queue lock to wait for the PI lock. When it puts the thread back and picks again, the thread it had picked, the head of the queue, has lost its turn to the next one.

**Cause**
Both places take the thread out with `DequeueOptions::Save` and put it back with `EnqueueOptions::Restore`. That pair says the thread is being placed again, not leaving and arriving. `RoundRobin::enqueue_thread()` took no notice of its options and appended every thread it was handed:

```cpp
auto RoundRobin::enqueue_thread(RunQueue &rq, Thread *thread, EnqueueOptions) -> Status {
    ...
    queue.enqueue(ctx);    // RrRunQueue::enqueue(): m_queue.push_back(ctx)
    ctx.runqueue_state().on_enqueue();
    return Status::Ok;
}
```

The FIFO's order is round-robin's only state. Nothing about a thread that round-robin reads changes between the two calls, so the only right place to put it back is where it was.

Fair ignores the pair too. `Fair::dequeue_thread()` and `Fair::enqueue_thread()` read neither option. Every enqueue places the thread from its lag with a fresh, whole request (`Fair::adjust_vlag()`), so a change of profile or a waiting pick can move a thread under Fair as well. `fair.cpp` is the user's, so that is item 4 of `docs/repairs/261216/kernel-task-sched.md`, not part of this change.

**Change**
The FIFO is kept in the order of stamps of arrival. Every thread that joins at the back is stamped with the queue's count of arrivals, and a restored thread goes back before the first thread stamped after it:

```cpp
auto RrRunQueue::enqueue(SchedulerState &ctx) -> void {
    ctx.m_rr.ticket = m_arrivals;
    m_arrivals += 1;
    m_queue.push_back(ctx);
    m_num_queued += 1;
}

auto RrRunQueue::restore(SchedulerState &ctx) -> void {
    DEBUG_ASSERT(ctx.m_rr.ticket < m_arrivals, "restored a context this queue did not stamp");
    auto place = m_queue.begin();
    for (auto const last = m_queue.end(); place != last; ++place) {
        if (place->m_rr.ticket > ctx.m_rr.ticket) {
            break;
        }
    }
    auto _ = m_queue.insert(place, ctx);
    m_num_queued += 1;
}
```

`RoundRobin::enqueue_thread()` now calls `queue.restore(ctx)` on `EnqueueOptions::Restore` and `queue.enqueue(ctx)` otherwise.

- **The order stays sorted.** Every thread but a restored one joins at the back with the newest stamp, from this queue's own count. That includes one rotated by `put_prev_thread()`, whose turn is over, and one that arrives by a wakeup, a steal or a migration. A restored one goes back in stamp order. Both places put a thread back into the queue they took it from, and only a thread of the Normal discipline exists today, so a restored thread always carries one of this queue's stamps. The assertion checks that the day a second discipline can hand a thread over.
- **A stamp, not a remembered neighbour.** `pick_and_lock_next_thread()` lets go of the run queue lock between `Save` and `Restore`. In that gap another CPU may steal the thread that stood behind the restored one, so a remembered neighbour can be gone by the time it is used. A stamp needs nothing else to still be in the queue.
- **The cost is a walk from the head, as far as the thread's place, and nothing caps it.** A pick's thread is the head, unless a directed yield named it. A changed thread can be anywhere, and the walk runs under the run queue lock with interrupts off. Round-robin is the bring-up discipline and its queues are a few threads long. If a queue grows long enough for the walk to matter, it is a choice of data structure to put to the user.
- **The stamp is a `u64` count of arrivals**, which does not wrap in the life of a machine.
- **The stamp lives in `RrState`**, next to `FairState`: one sub-struct for each discipline with private per-thread state.

**Reference**
Linux keeps the place the other way round. Its real-time class takes a task off its priority's FIFO and puts it back only when the dequeue moves it. A `DEQUEUE_SAVE` without `DEQUEUE_MOVE` leaves the entity on its list (`move_entity()`, `__dequeue_rt_entity()` and `__enqueue_rt_entity()` in `kernel/sched/rt.c`, after the contract on `DEQUEUE_SAVE` and `DEQUEUE_MOVE` in `kernel/sched/sched.h`). That works where the run queue lock is held from the save to the restore. Here `pick_and_lock_next_thread()` lets go of the lock in between, and a thread left in the FIFO could be stolen meanwhile. So the thread leaves the FIFO, and the stamp brings it back.

A change of priority does move a task. Its priority-inheritance counterpart, `rt_mutex_setprio()` (`kernel/sched/core.c`), passes `DEQUEUE_SAVE | DEQUEUE_MOVE`. The task goes to the tail of its new priority's list when its priority rose, and to the head when it fell (`ENQUEUE_HEAD`; `__sched_setscheduler()` does the same). Round-robin here has one list and no priorities, so it has no such move to make. The stamps are this project's own design.

**Verification**
- Build: `out/pi` and `out/pi-fair` build with no warning. clang-tidy reports nothing on the lines changed (its findings in `scheduler_state.hpp` are on functions this change does not touch).
- Test, round-robin: `SMP=4 python3 scripts/kshell_run.py --out out/pi 'ktest sel=RrPlace.*'` ran 2 and passed 2, logging `trial 0: 3 spinners waiting, the head kept its place` and `trial 0: the pick that waited ran the head`. With the PI suites (`RrPlace.*:PiResched.*:PiWake.*:MutexPi.*:PiPropagate.*:OverrideStress.*:PiChain.*:PiPark.*`), 23 of 23 passed on the first form of the tests.
- Mutation: with `RoundRobin::enqueue_thread()` appending on `Restore` as before, both tests failed, with `the head moved` and `the pick that waited ran another thread`. They passed again once `rr.cpp` was restored byte for byte.
- Under Fair both tests skip.
- `boot_check` on the first form of the change: `out/pi` booted dbg (48 passed, 5 skipped) and rel (46 passed, 8 skipped), with 186 host tests and 136 ktests passed and none failed. `out/pi-fair` booted both images. The final form is checked before the commit.
- Review: an adversarial review found one problem in the code. The first test could misjudge a trial that caught a pick between its `Save` and its `Restore`; it now throws such a trial away. It also found five problems in this record, and a guard that is only latent. All are dealt with here: the claim that Fair was not affected, the untested pick path (now `APickThatWaitsKeepsThePickedThreadFirst`), the cost, the Linux references, the template, and the assertion in `restore()`.
- Not measured: what this does to `inversion.bench`. The next stage of `docs/perf/261215/priority-inversion.md` measures the tree with it.

**Deliberately not done**
- **Fair's half.** Fair re-places a thread from its lag with a fresh request on every enqueue, `Restore` or not. That is item 4 of `docs/repairs/261216/kernel-task-sched.md`, for the user.
- **The wakeup that rotates the running thread** (`docs/repairs/261216/kernel-task-sched.md` item 1). It is another path, and still sends the running thread to the back.

**How it was found**
The review of the previous change (`docs/changes/261216/kernel-task-sched.md`) read `on_thread_profile_changed()`. It saw the `Save`/`Restore` pair go through `RoundRobin::dequeue_thread()` and `RoundRobin::enqueue_thread()`, and saw the second ignore its options and append. A re-check found the same pair in `pick_and_lock_next_thread()`.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why must a thread taken out with `Save` and put back with `Restore` go back to the same place under round-robin?
- Why does a remembered neighbour not work for the pick's path, where a stamp does, and how does Linux avoid needing either?
- Why does `put_prev_thread()` give the running thread a new stamp instead of keeping its old one?
