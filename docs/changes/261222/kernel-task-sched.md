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
