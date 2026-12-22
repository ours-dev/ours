# kernel-task-sched changes

## Fair keeps the lag of a thread it places in the queue again, so a woken thread that is owed service runs (2026-12-22)

**Files**
- `kernel/kernel/task/fair.cpp` — `Fair::adjust_vlag()` places a thread with `placement_lag()` of its lag; `Fair::update_vlag()` bounds the lag it records
- `kernel/include/ours/task/scheduler_common.hpp` — `placement_lag()`, and a `static_assert` that a thread placed with it keeps its lag
- `kernel/include/ours/task/scheduler_state.hpp`, `kernel/include/ours/task/scheduler.hpp` — two comments that named what moved
- `kernel/tests/fair_lag_test.cpp` — `FairLag.AThreadPlacedAgainIsOwedTheSame` and `FairLag.AShortSleeperDoesNotWaitOutASlice`
- `kernel/tests/scheduler_test_access.hpp`, `kernel/tests/rr_place_test.cpp` — the tests' one door into the scheduler, moved out of the round-robin test
- `kernel/tests/BUILD.gn` — the new test

**Symptom**
Under `sched_normal_discipline = "fair"`, a thread that sleeps 5 ms and works 200 us beside one that never stops uses far less than its half of the CPU, and still about every ninth wake ran one slice late, 64 ms. Beside four that never stop, a late wake waited up to 263 ms. In `inversion.bench`, the high thread a `Mutex` was handed to waited a slice in most rows of the `boosted` cases.

**Cause**
Fair runs a thread only while its lag, the queue's mean virtual time less its own, is not negative: only while it is owed service. A thread that sleeps takes its lag with it and is placed at the mean less that lag when it wakes.

The mean it is placed against does not have the thread in it. Once the thread is in, the mean moves toward it. Among threads of weight `W`, a thread of weight `w` placed with a lag `x` is left with `x * W / (W + w)`. One example, two threads of equal weight, so half is lost at each placement:

| wake | lag it is placed with | lag it is left with |
|---|---|---|
| 1 | 40 ms | 20 ms |
| 2 | 20 ms | 10 ms |
| ... | halved at each wake | |
| 9 | under the 0.1 ms or so its own work costs | below zero |

At the ninth wake the thread owes service, is not eligible, and the other thread is picked for a whole slice. That wait gives it 32 ms of lag again, and it starts over.

The place for this correction was an empty block in `adjust_vlag()`. The slice is what makes each miss cost 64 ms, but a shorter slice only makes the same miss cheaper.

**Change**
Before:

```cpp
auto ideal_vruntime = runtime.queue<Discipline::Normal>().avg_vruntime();
auto vlag = ctx.m_fair.vlag;
```

After:

```cpp
auto &rq = runtime.queue<Discipline::Normal>();
auto ideal_vruntime = rq.avg_vruntime();
auto vlag = placement_lag(ctx.m_fair.vlag, ctx.weight(), rq.total_weight());
```

`placement_lag()` is `lag * (W + w) / W`, the inverse of the loss, with an exact product. A thread that joins an empty queue is the mean itself and is placed at it.

`update_vlag()` now bounds the recorded lag to two of the thread's own requests, either way. The loss had hidden the need for it: whatever a lag grew to was halved at each wake. Now it comes back in full, so what other threads joining and leaving add to it would stay.

Set aside:

| Option | Why not |
|---|---|
| A shorter slice alone | The lag still runs out; each miss is shorter and as frequent |
| Looking again after 1 ms at a waiter that is not eligible, alone | Tried in a scratch build: right beside one thread (0 late), wrong beside four (28 to 34 of 200 late), because the lag is still lost |

**Reference**
Linux `place_entity()` (`kernel/sched/fair.c`, local checkout at `62cc90241548`): `lag *= load + weight; lag /= load`. The bound is `entity_lag()` there, one longest slice plus a tick, scaled by the weight. The bound here is two requests, in the thread's own slice.

**Verification**
- Build: `out/rr` and `out/fair` build with no warning. clang-tidy reports nothing on the lines changed.
- Test, before the change: both `FairLag` tests fail. 17 of 17 placements change the lag, and 7 of 60 wakes are over half a slice late. After it: 0 of 9, and 1 of 60.
- `boot_check` with tests: round-robin and Fair both 141 ktests passed, 0 failed, 19 skipped, 186 host tests passed, dbg and rel booted.
- Wakes over 10 ms late, by a probe that is not in the tree (a thread that sleeps 5 ms and works 200 us; 200 wakes a boot, three boots; QEMU `tcg`, 4 CPUs):

| beside | before, of 200 in each boot | after, of 600 |
|---|---|---|
| 1 busy thread | 22 to 23 | 3 |
| 4 busy threads | 28 to 33 | 0 |

  The shares did not move: 5.0 to 1 for priorities 23 and 15 (5.07 by the weights) and 25.2 to 1 for 31 and 15 (25.7).
- `inversion.bench` under Fair, three boots of each build in turns, 30 rows a case: `h handoff` over 10 ms falls from 30 and 23 of 30 (`1-medium-boosted`, `2-medium-boosted`) to none in any case, 65 ms to 0.1 at the median. It was a repair item of its own, whose cause was not known, and it was this one. `docs/perf/261215/priority-inversion.md`, stage 3.
- `waitkey.bench` under Fair moved in two places, neither for the better everywhere, and both have another cause (`docs/perf/261218/wait-queue-key.md`, "Under Fair after 2026-12-22"):
  - a hand-off of the typical case takes 113 us instead of 173 with two threads, and 84 instead of 24 with three. All of the difference is a spin of 150 us in the `Mutex` that should not happen (`docs/repairs/261222/kernel-sync.md` item 1);
  - the high thread waits one critical section more in 22 of 120 rows of the best cases with sections of 1 and 10 ms, and in none before (item 9 of `docs/repairs/261103/kernel-task-sched.md`).
- Not tested: the bound. No test reaches it, and no run was checked for reaching it.
- Not measured: hardware, a machine with more than one NUMA node, a long stress run.

**Deliberately not done**
- **Looking again at a waiter that is not eligible yet.** The first wake after a thread's own first work still waits a slice, and so do the rows above. Item 9 of `docs/repairs/261103/kernel-task-sched.md`.
- **The deadline of a thread that is put back without having slept.** It still gets a fresh request. Item 4 of `docs/repairs/261216/kernel-task-sched.md`.
- **The slice of 64 ms.** It is shared with round-robin and needs a measurement of its own.
- **Fair as the default.**

**How it was found**
The question was whether Fair can replace round-robin. Its tests passed and its shares followed the weights, but a sleeper's wakes had a tail of exactly one slice. A trace of that thread's lag at each wake halved every time, 40, 20, 10, 5 ms, until it went below zero, and the next pick was the other thread. Multiplying the lag by `(W + w) / W` for that one thread removed the tail beside one busy thread and beside four. Looking again after 1 ms instead removed it only beside one, so the loss is the cause and the missed look is a second, smaller one.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why does a thread placed at the mean less its lag end up with less than that lag?
- Why did the late wakes come about every ninth time and not at random?
- Why did the lag need no bound before this change, and need one after it?

## Fair keeps a request across picks, and ends a slice when a thread that owes a little is owed service again (2026-12-22)

**Files**
- `kernel/kernel/task/fair.cpp` — `Fair::start_request()` is the one writer of the virtual deadline; `Fair::slice_left()` answers how long a pick may run
- `kernel/include/ours/task/schedule.hpp`, `kernel/kernel/task/scheduler.cpp` — `slice_left`, a method every discipline has to have; `Scheduler::set_next_thread()` sets the preemption deadline from it
- `kernel/include/ours/task/rr.hpp`, `kernel/kernel/task/rr.cpp` — round-robin answers with its whole slice, as before
- `kernel/include/ours/task/scheduler_common.hpp` — `to_real_time()` and `time_until_eligible()`, each with a `static_assert`
- `kernel/include/ours/task/scheduler_state.hpp` — `FairState::is_awaiting_first_run`, and comments
- `kernel/tests/fair_request_test.cpp`, `kernel/tests/scheduler_test_access.hpp`, `kernel/tests/BUILD.gn` — three tests, and the reading of the waiting threads they need
- `kernel/tests/preempt_test.cpp`, `kernel/tests/tick_replace_test.cpp`, `kernel/include/ours/time/timer_queue.hpp` — what they said about a slice

**Symptom**
Under `sched_normal_discipline = "fair"`:
- a thread that worked 200 us, slept, and woke owing those 200 us waited 64 to 68 ms for the CPU, one slice, in 20 of 20 trials beside one busy thread and beside three;
- a busy thread that lost the CPU in the middle of a request came back with a whole new one, 98 times of 99;
- a thread that yields could stand two requests before its deadline.

**Cause**
A request is one slice of service. How much of it is left was kept in two places: the virtual deadline, and the execution time at the last pick, from which the preemption deadline was set. `Fair::set_next_object()` wrote both at every pick. So "the request is spent" meant "a slice has gone by since the last pick".

The second half is who ends a slice. Fair runs a thread only while it is owed service. A waiting thread that owes a little becomes owed it again because the running thread is charged, and nothing else happens then: no wakeup, no block, no interrupt. The CPU's one alarm was set a whole slice away, so the thread waited for that:

| time | busy thread | woken thread | alarm before | alarm now |
|---|---|---|---|---|
| 0 | picked again, nobody else may run | wakes, owes 100 us | in 64 ms | in 0.2 ms |
| 0.2 ms | runs | owes nothing | in 64 ms | fires, the woken thread runs |
| 64 ms | slice over | runs | fires | |

**Change**
1. The request is kept in one place, the virtual deadline. `start_request()` writes it, at a placement, when the last request is spent and at a yield. A pick does not.

```cpp
auto Fair::start_request(SchedulerState &object) -> void {
    object.m_fair.vdeadline =
        object.m_fair.vruntime + to_virtual_time(object.m_timeslice.length(), object.weight());
}
```

2. A yield starts a request where it added one. It added to a deadline that every pick wrote again. With the pick gone the additions would have piled up without bound.

3. How long a pick may run is the discipline's answer. Before, in `Scheduler::set_next_thread()`:

```cpp
m_run_queue.set_preemption_deadline(ctx.remaining_slice());
```

After:

```cpp
m_run_queue.set_preemption_deadline(ctx.schedule()->slice_left(m_run_queue, next));
```

Fair answers with what is left of the request, or less: the time until a waiting thread it has to look out for is owed service. For a waiting thread at virtual time `v`, with the queue's weight `W`, its weighted sum `S` and its zero `z`, that is when `S` has grown to `W * (v - z)`, and `S` grows with the running thread's clock alone.

Which waiting threads those are is the decision in this change:

| option | what it costs | |
|---|---|---|
| None, a whole request each time | the symptom | |
| When the running thread is picked again because nobody else may run: all of them | nothing that is not owed: it would not run if any of them could | taken |
| When the pick came from the queue: a thread that woke and has not run since, if its deadline comes before those of all who are owed service | at most one more pick for each wakeup | taken |
| Every waiting thread, always | two busy threads level with each other cut each other short over and over: 664 switches a second instead of 15, in a scratch build | |
| Every waiting thread with an earlier deadline than the pick's | near-ties again: a sliver of the other thread between two halves of a slice | |
| Look again after a fixed time | a constant to choose, and wrong by up to that much | |
| Let a thread that owes little run anyway | a thread could take more than its share by sleeping often | |

The third row goes beyond the repair item, which asked for the second only. Beside one busy thread the second is enough. Beside three the pick after a wakeup is another busy thread and not the running one: without the third row 11 of 20 trials stay late, in a scratch build.

**Reference**
- Linux `update_deadline()` (`kernel/sched/fair.c`, local checkout at `62cc90241548`) writes the deadline only when the virtual time has reached it, and `place_entity()` does at a placement. `yield_task_fair()` gives up what is left of the request too, but by moving the virtual time to the deadline, so the thread also owes it. Here the virtual time stays where it is.
- `hrtick_start_fair()` there computes the time to the virtual deadline as `to_real_time()` does. It does not look at who becomes eligible before then: every tick looks again. This kernel has no tick to look on, so the alarm has to be set for it.
- Zircon `Scheduler::ClampToEarlierDeadline()` (`zircon/kernel/kernel/scheduler.cc`) is that alarm, for its deadline threads: it ends a slice at the start time of a waiting thread that has an earlier deadline.

**Verification**
- Build: `out/rr` and `out/fair` build with no warning. clang-tidy reports nothing on the lines changed.
- `FairRequest` tests under Fair, before and after:

| test | before | after |
|---|---|---|
| `AThreadKeepsItsRequestWhenItLosesTheCpu` | 98 of 99 turns cut short come back with another deadline | 0 of 98 |
| `AYieldAsksForNoMoreThanOne` | 156.7 ms ahead, a request being 78.4 | 78.4 ms |
| `AThreadThatOwesALittleWaitsThatLongOnly`, beside 1 and beside 3 | 20 of 20 and 20 of 20 late, up to 68.5 ms | 0 and 0, up to 3.5 ms |

- `boot_check` with tests: round-robin 141 ktests passed, 0 failed, 22 skipped, Fair 144 passed, 0 failed, 19 skipped; both 186 host tests passed, dbg and rel booted.
- `ktest sel=Preempt.*` with its skip taken out, three boots of each: before, all three fail with turns of 130 to 131 ms, two slices; after, all three pass and the longest turn is 66.7 ms. The test's bound is one slice under both disciplines now. The skip stays: whether the bounds hold in the default build is `docs/repairs/261107/preempt-bounds.md`.
- What it costs and moves, by a probe that is not in the tree (threads pinned to one CPU, one boot of each version side by side, QEMU `tcg`, 4 CPUs). 6 s for the first four rows, medians of three boots, 50 s for the others, where the sleeper sleeps 5 ms and works 200 us:

| threads | switches a second | picks a second | wakes over 10 ms late | waited in those, ms |
|---|---|---|---|---|
| 2 busy | 15 → 15 | 15 → 17 | | |
| 4 busy | 15 → 15 | 15 → 15 | | |
| 2 busy, 5 to 1 by weight | 4 → 4 | 15 → 17 | | |
| 4 busy, four weights | 12 → 12 | 15 → 18 | | |
| 1 busy, 1 sleeper | 303 → 303 | 303 → 339 | 24 → 3 of 7,600 | 1,600 → 65 |
| 4 busy, 1 sleeper | 277 → 287 | 277 → 287 | 90 → 85 of 6,900 | 6,076 → 6,094 |
| 4 busy, 1 sleeper 5 times their weight | 307 → 317 | 307 → 317 | 19 → 85 of 7,700 | 1,269 → 1,192 |

  The shares by weight are the same to 0.2 percent over 50 s and to the spread of the boots over 6 s.
- **Beside several busy threads the late wakes are not fewer, and beside a heavier sleeper there are more and shorter ones** (the longest 68 ms before and 30 after). What a thread that sleeps uses up by working it is owed again only by waiting, so the time it waits in all is fixed by the weights, and the last column does not move. What moves is how it is cut up: a busy thread's request used to start over at each pick, so the wait was for a whole slice, and is now for what is left of one.
- `waitkey.bench` and `inversion.bench` under Fair: `docs/perf/261218/wait-queue-key.md` and `docs/perf/261215/priority-inversion.md`, stage 4. In short: the high thread of `inversion.bench` waits 8 percent longer in most cases, an effect of where its window begins, and `waitkey.bench` still has a tail, for another reason than the repair item said.
- Not tested: that the time to look again is right after a waiting thread has left the queue, stolen or with another weight. The mean moves then and nobody sets the deadline again. A pick that comes too early finds nobody and sets it once more, one that comes too late is late by the rest of the request at most.
- Not measured: hardware, a machine with more than one NUMA node, a long stress run, the time a pick takes. It walks the queue once more, up to the first thread that is owed service, as the pick itself does.

**Deliberately not done**
- **Letting the running thread compete in the pick.** Under Fair every wakeup of a thread that is owed service still takes the CPU, whatever the deadlines. Item 2 of `docs/repairs/261216/kernel-task-sched.md`, which now says what `slice_left()` needs when that changes.
- **The deadline of a thread that is put back without having slept.** It still gets a fresh request. Item 4 there.
- **The slice of 64 ms**, and **Fair as the default.**

**How it was found**
The two-slice turns of `preempt.test` were recorded on 2026-11-04 with a model for a cause and no run that showed it. The late wakes that were left after the lag was kept (the entry above) pointed at the same place from the other side.

The entry above also blamed this for the rows of `waitkey.bench` that wait one section more. That was right for a part of them. After this change 22 of 120 rows still did, against 31 before in the same boots, so every pick on that CPU was traced. In all 11 slow rounds caught, with sections of 10 ms and 16 waiters, the high thread was owed service when the other was picked. The other had the earlier deadline: it had just been handed the gate, and carries the weight of the 15 threads that wait for it, 16 against the high thread's 5. That pick is what priority inheritance is for. The scratch build that had "fixed" it by looking again after 1 ms had overruled it.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why does a thread that owes 100 us of virtual time wait for more than 100 us, and what decides how much more?
- Why must a thread that already had the CPU not end the slice of one picked from the queue?
- Why did the number of late wakes beside four busy threads not fall, and which sum shows that nothing was lost?
