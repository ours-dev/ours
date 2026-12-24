# kernel-task-sched changes

## One preemption question, idle CPUs told, busy CPUs balanced (2026-12-23)

**Files**
- `schedule.hpp`, `fair.cpp`, `rr.cpp`, `rr.hpp` — `evaluate_preempt()`
- `scheduler.cpp`, `scheduler.hpp`, `balancer.cpp`, `balancer.hpp` — `cpus_to_tell()`, `idle_cpu_for()`, `balance_if_due()`
- `sched_domain.hpp`, `options.hpp`, `scheduler_domains.hpp` — the `balance-period-ms` knob
- `balancer_test.cpp`, `steal_test.cpp`, `sched_domain_test.cpp`

**Symptom**
Repair items 22 and 23 of `docs/repairs/261103/kernel-task-sched.md`, and two entries of the discipline interface for one question.

**Cause**
Nothing told a halted CPU that a thread waited, and a CPU looked for a busier one only when idle.

**Change**
`unpark_preempt` and `profile_changed_preempt` are `evaluate_preempt`, with the old weight for a reweight; the answers are unchanged. A thread that comes to a busy queue, or whose affinity widens there, wakes an idle CPU that may take it. A preemption, at most once in `balance-period-ms` (32), runs `steal_work()` for its CPU.

**Reference**
`kernel.sched.steal.balance-period-ms`, 0 for never.

**Verification**
`Balancer.AThreadLetOntoAnIdleCpuIsTakenWithoutBeingProdded` and `Balancer.ABusyCpuTakesFromABusierOne` failed before. `./ours test`: SMP=4, Fair ktest 211 passed, 17 skipped, default 188 and 40; SMP=1, 138 and 90 on both; no failures. Four nodes (`NUMA=1`, `mm_numa=true`): the first of those two tests failed on both builds, having assumed that its two CPUs share a node. It now starts as many threads as the tier between them asks for, and `Balancer.*` passed three runs on each; the full suites were not rerun. SMP=8: `ktest sel=all` once per build, one failure each, `ABusyCpuTakesFromABusierOne` (repair item 22). An earlier eight-CPU Fair run failed twelve timing tests, which did not reproduce; that laptop was on battery with another measurement running and reported a thermal emergency minutes later. The repeated eight-CPU rounds stopped at `Handoff.*`, since the shell drops what follows 127 characters of a line, so `Charge`, `Balancer`, `Steal` and `Hotplug` ran once per build there. Run on their own five times per build, those four failed `ABusyCpuTakesFromABusierOne` every time and passed the rest. clang-tidy: nothing on changed lines. `./ours docs`: no findings. No benchmark.

**Deliberately not done**
No quiet wake under Fair: a throwaway count found 0 to 6 of about 4500 arrivals a second on busy CPUs could have stayed quiet. The enqueue and dequeue option sets are not replaced by reason enums, which would drop combined and unused values. The guard does not collect reschedule requests. The mean a look aims at counts CPUs that may not run the waiting threads, so affinity can leave a split.

**How it was found**
The scheduler review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does the steal test turn balancing off?
2. Which thread's affinity picks the idle CPU when the running one gives way?
3. Why is no run queue lock held around a periodic look?

## A pick of the running thread leaves it in place (2026-12-23)

**Files**
- `kernel/kernel/task/scheduler.cpp`, `scheduler.hpp` — `evaluate_next_thread()` takes the mode; `set_slice_deadline()`; `num_kept()`
- `kernel/kernel/task/rr.cpp`, `rr.hpp` — `update_thread()`
- `schedule.hpp`, `scheduler_state.hpp`, `timer_queue.hpp` — the contracts
- `kernel/tests/keep_test.cpp` — `Keep.*`

**Symptom**
Finding F3 of `DESIGN.md`: a reschedule that chose the running thread again still put it back and took it up.

**Cause**
The pick's two halves ran whatever the answer was.

**Change**
A running thread picked again keeps its placement and on_cpu; only its slice deadline is set again. A yield runs both halves, as `set_next_thread()` is where Fair clears `has_yielded`. Round-robin, which started a slice in `set_next_thread()` alone and charged nothing while a thread ran, charges in `update_thread()` and starts another slice when one is spent. `fair.cpp` is unchanged.

**Reference**
None.

**Verification**
`Keep.ARescheduleThatPicksTheRunningThreadLeavesItThere` counted 0 kept of 20000 before and 20000 after. `Keep.ALoneThreadIsInterruptedOnceASlice` passed before, failed with the core change alone under round-robin (7360 and 7860 preemption deadlines in 25 slices) and passes with `update_thread()`. `./ours test`: default ktest 186 passed, 40 skipped; Fair 209, 17 skipped; one CPU, 138 and 88, both builds; no failures. The scheduling tests on eight CPUs, five rounds each build, no failures. A reschedule that keeps the thread: Fair 2912 ns against 3151, medians of 10 alternating runs, ranges 2507 to 3467 and 2811 to 3587.

**Deliberately not done**
No rename to `evaluate_preempt` and no reason arguments: they change `fair.cpp`. A wake in the running thread's discipline still always asks for a reschedule. The comment on `TimerQueue::set_preemption_deadline()` was not put into slots; only the function it names changed.

**How it was found**
The scheduler review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does a yield still run `put_prev_thread()` and `set_next_thread()`?
2. Why did a spent slice under round-robin end the next deadline as soon as it was set?
3. What keeps another CPU off the stack of a thread that was kept?

## Balancer chooses a thread's CPU; the scheduler moves it (2026-12-23)

**Files**
- `kernel/include/ours/task/balancer.hpp`, `kernel/kernel/task/balancer.cpp` — new: `select_target_cpu()`, `steal_work()`, the steal counters
- `kernel/include/ours/task/scheduler.hpp`, `kernel/kernel/task/scheduler.cpp` — `pull_queued()` is what is left of `steal_work_from()`
- `idle_thread.cpp`, `steal_policy.cpp`, `steal_bench.cpp`, `steal_test.cpp`, `thread.hpp` (a friend), `BUILD.gn`
- comments and documents that named the old functions
- `kernel/tests/balancer_test.cpp` — `Balancer.*`

**Symptom**
Finding F7 of `DESIGN.md`: where a thread should run, and how much to steal, were members of the class that switches contexts.

**Cause**
`steal_work_from()` chose and moved in one function.

**Change**
`Balancer` reads counts and loads and owns no queue. `Scheduler::pull_queued()` takes the threads that may move from a source and queues them on itself; the balancer hands it a function that, under the source's lock, answers how much may go. The counter names are unchanged.

**Reference**
None.

**Verification**
`Balancer.AWokenThreadGoesToTheLeastLoadedCpuItMayUse` passed before the split and after, and failed 6 runs of 6 with the choice changed to the first allowed CPU. `./ours test`: default ktest 184 passed, 40 skipped; Fair 207, 17 skipped; one CPU, 137 and 87, both builds; no failures. Stealing, placement and hotplug tests on eight CPUs, four rounds, 15 of 15; on four NUMA nodes, two rounds, 6 of 6. clang-tidy reports nothing on the changed lines.

**Deliberately not done**
No new balancing policy: items 22, 23 and 36 of `docs/repairs/261103/kernel-task-sched.md` stay open. The idle thread's look goes through one indirect call per tier, not measured. The path where a thief goes offline between the two steps has no test. The comment on `CpuLocal::Current::get()` was not put into slots; only the function it names changed.

**How it was found**
The scheduler review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does the source's lock have to be held when the budget is asked for?
2. Which of the two, `Balancer` or `Scheduler`, would a periodic push change?
3. Why does `pull_queued()` hold preemption off itself, though its caller already does?

## A context switch carries no PI lock; `on_cpu` keeps a stack to one CPU (2026-12-23)

**Files**
- `kernel/include/ours/task/scheduler_state.hpp` — `on_cpu()`
- `kernel/kernel/task/scheduler.cpp` — the pick takes no PI lock; `switch_context()` lets a blocking thread's lock go around the switch; wake, affinity move and steal wait for or pass over `on_cpu`; `interrupt_if_running()`
- `kernel/kernel/task/thread.cpp`, `thread.hpp` — preempt, reschedule and yield take no PI lock; `suspend_or_kill()` asks the scheduler to interrupt; thread states are read once
- `kernel/kernel/task/scheduler_migrator.cpp`, `scheduler_pi.cpp` — the move waits; a comment
- comments that described the hand-off: `owned_wait_queue`, `chain_spin_lock`, `spin_lock.hpp`, `schedule.hpp`; `.agents/skills/kernel-design/references/task.md`
- `kernel/tests/handoff_test.cpp` — `Handoff.*`; `rr_place_test.cpp` loses the case of a pick that waits
- `.agents/tasks/sched-core/model.py` — the model

**Symptom**
Finding F4 of `DESIGN.md`: every preemption took a PI lock, and the pick had to let go of the run queue lock and put the picked thread back when it could not take the next one's.

**Cause**
The next thread's PI lock was what kept a second CPU off a stack still in use.

**Change**
`SchedulerState::m_on_cpu`, set by the pick and cleared by the CPU once it has switched away, before anything that takes a lock. A wake and an affinity move wait for it, a steal passes the thread over, a reaper finds it clear. A preemption takes the run queue lock alone. A block holds its own PI lock from the reason to the switch and takes it again when it runs, so callers are unchanged.

`suspend_or_kill()` relied on a running thread not leaving its CPU while its PI lock was held. It reads the CPU under the run queue lock instead.

**Reference**
Linux `task_struct::on_cpu`, `finish_task()` and the wait for it in `try_to_wake_up()`.

**Verification**
`model.py` passes over 2,408,146 states, and each of its six mutations fails. `Handoff.*` failed before and passes. `./ours test`: default ktest 183 passed, 40 skipped; Fair 206, 17 skipped; no failures, nor on one CPU (137, 86 skipped, both builds) nor on the UBSan variant. The concurrency tests on eight CPUs, six rounds on Fair: 30 or 31 of 31, the one failure being item 5 of `docs/repairs/261222/kernel-task-sched.md`, which fails as often without this change. `switch.bench`, Fair, dbg: 12.8 µs a yield, median of 5 runs from 10.4 to 14.0, against 15.0 µs before: not slower, and too noisy to claim more. `--variant up` did not run: the script found no `gen/build/verify` directory.

**Deliberately not done**
The wake of an owned queue still takes a waiter's lock without waiting where it did (`lock_for_wake_operation_locked()`), though the switch that was the reason takes no lock. A wake spins on `on_cpu` with no remote queue of wakes.

**How it was found**
The scheduler review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why can a CPU waiting for `on_cpu` not deadlock with the CPU that will clear it?
2. Why must a thread that was on the migrating list be placed without its PI lock?
3. Why does `suspend_or_kill()` need the run queue lock to send its interrupt?

## One place decides whether a change to a queue asks for a reschedule (2026-12-23)

**Files**
- `kernel/include/ours/task/scheduler.hpp`, `kernel/kernel/task/scheduler.cpp` — `Scheduler::preempt_if_needed()` replaces `unpark_preempt()`; `do_unpark_thread()` and `finish_transition()` answer it, and their callers send the request
- `kernel/kernel/task/scheduler_pi.cpp` — `Pi::common()` asks it in place of its own comparison
- `kernel/kernel/task/scheduler_migrator.cpp` — `move_queued_thread()` answers it
- `docs/api/kernel/include/ours/task/scheduler.hpp.md` — regenerated

**Symptom**
None seen. Finding F3 of `.agents/tasks/sched-core/DESIGN.md`, from reading the code.

**Cause**
A wake, a move and a change of weight each decided on their own whether the CPU should pick again, and the wake and the moves sent the request whatever the answer was.

**Change**
`preempt_if_needed()` answers for all three under the run queue lock: an idle CPU or a lower running discipline, yes; a higher one, no; the same one, `profile_changed_preempt` for a change of weight, and yes for a thread that came in. The caller sends the request after it lets the lock go. No behaviour change is intended.

**Reference**
Linux `wakeup_preempt()` and `prio_changed()`, one test by scheduling class before the class is asked.

**Verification**
`./ours test`: default build ktest 183 passed, 0 failed, 40 skipped; Fair build 205 passed, 0 failed, 18 skipped. No new test, as nothing is meant to behave differently. One earlier run of the default build failed `PageQueues.FilesPagesByKindAndAgesThem` and `MemoryPressure.TheGateIsNeverShutOnALevelNoLongerInForce` while the host was sleeping and waking; both passed three times alone and in the full rerun.

**Deliberately not done**
The pick is not handed the running thread and `put_prev`/`set_next` still run when the pick answers it (D3, `DESIGN.md`). `unpark_preempt` keeps its name and signature, as `fair.cpp` implements it, so a wake in the running thread's own discipline still always reschedules.

**How it was found**
The scheduler review.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is a yes returned to the caller and not sent from inside `preempt_if_needed()`?
2. Why does a woken thread of the running discipline reschedule even when `unpark_preempt` would answer no?
3. What would stop working if `Fair::set_next_object()` did not run for a thread picked again?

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

## Fair weighs the running thread in its pick, so a wakeup takes the CPU only when the woken thread wins (2026-12-22)

**Files**
- `kernel/kernel/task/fair.cpp` — `Fair::evaluate_next_thread()` keeps the running thread when it wins; `Fair::slice_left()` ends its slice when it no longer would; `Fair::yield_thread()` keeps it out of the pick it asks for
- `kernel/include/ours/task/scheduler_common.hpp` — `time_until_ineligible()`, with a `static_assert`
- `kernel/include/ours/task/scheduler_state.hpp` — `FairState::has_yielded`
- `kernel/tests/fair_pick_test.cpp`, `kernel/tests/BUILD.gn` — four tests
- `kernel/tests/scheduler_test_access.hpp`, `kernel/include/ours/task/scheduler.hpp` — the reading of the running thread they need
- `docs/repairs/261216/kernel-task-sched.md` — item 2 is gone; `docs/repairs/261222/kernel-task-sched.md` — item 1, what the measurement uncovered
- `.agents/skills/kernel-design/references/task.md` — what a reschedule does under Fair

**Symptom**
Under `sched_normal_discipline = "fair"`, every reschedule that found a waiting thread owed service took the CPU from the running one, whatever their deadlines. A new thread woken beside a running one that was owed 46 ms of CPU time more, with an earlier deadline, had the CPU within 60 us, 6 times of 6.

**Cause**
EEVDF picks among all the threads that are owed service the one with the earliest virtual deadline. The running thread is one of them. Fair keeps the running thread out of the tree the pick walks, because its virtual time moves while it runs and a tree must not hold a moving key. `Fair::evaluate_next_thread()` then walked the tree and returned the first thread that was owed service, and never looked at the running one. So the pick answered "who of the others is next", and the scheduler read it as "who is next".

A reschedule only asks for a comparison. With the running thread missing from it, asking was already losing. That is also why nothing could ask for a reschedule after a change of weight without switching out the thread it had just boosted.

**Change**
1. The pick weighs the running thread. One example, two threads of equal weight and a request of 64 ms:

| time | event | before | now |
|---|---|---|---|
| 0 | A starts its turn, owed about half a request | A runs | A runs |
| 1 ms | C is woken: owed nothing and owing nothing, its deadline later than A's | C runs, A waits | A runs on |
| 47 ms | A has had what it was owed | | C runs |
| 61 ms | A's request would end | | |

Before, at the end of `Fair::evaluate_next_thread()`:

```cpp
    if (iter == rq.end()) {
        return 0;
    }

    return Thread::of(&*iter);
```

After:

```cpp
    if (iter == rq.end()) {
        if (wants_to_run_on) {
            return curr;
        }
        return nullptr;
    }

    if (wants_to_run_on && !curr_entity.m_fair.has_yielded && rq.is_eligible(curr_entity) &&
        curr_entity.virtual_deadline() <= iter->virtual_deadline()) {
        return curr;
    }
    return Thread::of(&*iter);
```

`wants_to_run_on` is a Fair thread that is still on this run queue: not one that blocks, exits or moves away. At an equal deadline the running thread stays, which saves a switch.

2. The slice ends when the running thread stops winning. A thread that is kept has beaten a waiting thread that is owed service. That one wins once the running thread owes, at 47 ms above, and nothing happens on the CPU then: no wakeup, no block. `Fair::slice_left()` took a thread that goes on running to mean that nobody else was owed, and has to tell two kinds of waiting threads apart now:

| waiting thread's deadline | it wins | the CPU picks again |
|---|---|---|
| earlier than the running thread's | once it is owed service | then, as before |
| later or equal | once it is owed service and the running thread is not | at the later of the two moments |

The second moment is `time_until_ineligible()`: the running thread's lag times `W / (W - w)`, because the mean follows it at its share `w / W` of the weights.

3. A yield is not a comparison. `Fair::yield_thread()` starts a new request, which moves the deadline a whole request away, and the thread could still win: when it is owed much, or when its weight makes its requests short. A thread that yields until another one has done something would then hold the CPU against it, for up to what it is owed. So a yield also sets `has_yielded`, and the thread stays out of the picks until it is next picked. When nobody else is owed service it runs on all the same.

Set aside:

| option | why not |
|---|---|
| Put the running thread back in the tree before the pick | The scheduler picks first and puts it back after (`Scheduler::evaluate_next_thread()`), for every discipline |
| Pick again as soon as the waiting thread is owed service, whatever its deadline | It is owed service already, so the CPU would pick over and over until the running thread owes: 1,200 to 2,100 picks in the 46 ms, measured |
| Make a yielding thread give up what it is owed, as Linux does | It would pay for a yield with its share of the CPU. `Fair::yield_thread()` was written not to |
| Keep the running thread for a minimum time or until it owes | Not asked for by the repair item, and a policy of its own |

**Reference**
- Linux `pick_eevdf()` (`kernel/sched/fair.c`, local checkout at `62cc90241548`) drops `curr` only when it is off the run queue or not eligible, and returns it when its deadline is the earliest. Two of its cases are not copied: `RUN_TO_PARITY`, which protects a slice from an earlier deadline, and the queue with one entity.
- Linux `yield_task_fair()` moves an eligible thread's virtual time to its deadline, so it is not eligible in the next pick. Zircon `Scheduler::Yield()` ends the thread's slice.
- Zircon `Scheduler::EvaluateNextThread()` keeps a current fair thread unless `DequeueEarlierFairThread()` finds an eligible one with an earlier finish time.

**Verification**
- Build: `out/rr` and `out/fair` build with no warning. clang-tidy reports nothing on the lines changed.
- `FairPick` tests under Fair, six trials each, before and after:

| test | before | after |
|---|---|---|
| `TheRunningThreadKeepsTheCpuFromALaterDeadline` | kept 0 of 6 | 6 of 6 |
| `AThreadThatWaitsRunsOnceTheRunningOneOwes` | fails: it does not wait, it runs within 60 us | runs after 46 to 50 ms, 1 to 3 ms after the running thread owes and 12 to 17 ms before its request ends |
| `AnEarlierDeadlineTakesTheCpu` | passes, within 100 us | passes, within 100 us |
| `AYieldGivesTheCpuUp` | fails: the thread it is to give the CPU to has run already | within 60 us of the yield |

- Each part of the change was taken out in turn, and one test fails for each: the yield that competes, the slice that does not end when the running thread owes, the CPU that picks over and over, and the running thread that wins whatever the deadlines.
- `boot_check` with tests: round-robin 143 ktests passed, 0 failed, 26 skipped, Fair 150 passed, 0 failed, 19 skipped; both 186 host tests passed, dbg and rel booted.
- What it moves, by a probe that is not in the tree (threads pinned to one CPU for 6 s, a sleeper sleeps 5 ms and works 200 us; three boots of each version, the two side by side; QEMU `tcg`, 4 CPUs; medians of the boots, and all boots together for the wakes):

| threads | switches a second | picks a second | wakes over 8 ms late |
|---|---|---|---|
| 2 busy | 15 → 15 | 18 → 19 | |
| 4 busy | 15 → 15 | 15 → 15 | |
| 2 busy, 5 to 1 by weight | 4 → 4 | 17 → 17 | |
| 4 busy, four weights | 12 → 12 | 18 → 21 | |
| 1 busy, 1 sleeper | 306 → 303 | 336 → 338 | 0 → 0 of 2,890 |
| 2 busy, 1 sleeper | 305 → 307 | 308 → 309 | 15 → 12 of 2,790 |
| 4 busy, 1 sleeper | 289 → 288 | 289 → 288 | 26 → 37 of 2,540 |
| 4 busy, 1 sleeper 5 times their weight | 319 → 318 | 319 → 318 | 29 → 29 of 2,910 |

  The shares by weight do not move beyond the spread of the boots. The median lateness of a wake is 1.1 to 1.3 ms in every row, before and after. In a first set of three boots the row that goes from 26 to 37 went from 48 to 50, so no difference is claimed there.
- **Why the switches do not fall**: busy threads of equal weight already switched only at the end of a request, when the one that ran owes and loses anyway. A thread that sleeps most of the time uses less than its share and is owed service when it wakes. Beside one busy thread that one owes then, as the lags add up to zero, and loses as before. Beside several this was not traced. What the change moves is a new thread, and a heavier thread that picks again while it is still owed service.
- **What it costs is the wait of a woken thread with a later deadline**: until the running thread has had what it was owed. Beside two busy threads, that is the 46 to 50 ms of the second test, where it was 60 us. The bound is what the running thread is owed: a heavier one, whose requests are short in virtual time, keeps the CPU over several of them.
- `inversion.bench` and `waitkey.bench` under Fair: `docs/perf/261215/priority-inversion.md`, stage 5, and `docs/perf/261218/wait-queue-key.md`. In short: with two medium threads and a holder raised by hand the high thread waits 15 percent less, because a holder that is owed service is no longer switched out at the end of each request. With two medium threads the high thread also runs 31 ms after the `Mutex` was handed to it instead of 0.1, for a reason of its own ("How it was found"). `waitkey.bench` does not move.
- One of the runs of `FairRequest.AThreadThatOwesALittleWaitsThatLongOnly` during this work failed, with 5 of 20 wakes late, while other programs kept the host busy. The two versions were then run side by side: 3 of 12 runs failed before the change and 2 of 6 after it, and 0 of 6 after it on a quieter host. So the test is sensitive to the host's load, and was before.
- Not measured: hardware, a machine with more than one NUMA node, a long stress run, the time a pick takes.

**Deliberately not done**
- **The lag of a thread whose weight changes.** It is a defect of its own, older than this change, and what delays the hand-off above. Item 1 of `docs/repairs/261222/kernel-task-sched.md`.
- **A reschedule after a change of weight.** It is a comparison under Fair now, so `Fair::profile_changed_preempt()` can be written. Item 3 of `docs/repairs/261216/kernel-task-sched.md`.
- **The wakeup under round-robin**, which still sends the running thread to the back. Item 1 there.
- **The slice of 64 ms**, and **Fair as the default.** With this change the slice decides how long a woken thread with a later deadline may have to wait, so its length matters more than it did.

**How it was found**
The item was found on 2026-12-16 by reading the pick beside Linux's. This change's own surprise was `inversion.bench`: the high thread ran 0.1 ms after the `Mutex` was handed to it before, and 31 ms after it now at the median, in every boot. A trace of the picks showed it owing 5 ms of virtual time when it woke, though it had run for 0.05 ms in all. A second trace, of every removal and placement, showed where that came from: the holder had inherited its weight with an unchanged lag, and the high thread's fell from +0.2 to -5.1 in that moment. A scratch build that scales the lag by the weights has the hand-off at 0.1 ms again.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why does the running thread have to stay out of the tree, and what does the pick owe it for that?
- When does a waiting thread that is already owed service get the CPU, and who wakes the CPU up for it?
- Why is a new request not enough to make a yield give the CPU up?

## Fair keeps what a thread is owed as service, so a change of its weight costs nobody else (2026-12-22)

**Files**
- `kernel/include/ours/task/scheduler_state.hpp` — `FairState::vlag` is `FairState::owed`, a weighted time
- `kernel/kernel/task/fair.cpp` — `Fair::update_vlag()` records it, `Fair::adjust_vlag()` places from it
- `kernel/include/ours/task/scheduler_common.hpp` — `placement_lag()` takes the service, and its `static_assert` covers a lag taken at another weight
- `kernel/tests/fair_lag_test.cpp` — two tests
- `docs/repairs/261222/kernel-task-sched.md` — gone, its one item is this one; `docs/repairs/261216/kernel-task-sched.md` — item 4 no longer refers to it

**Symptom**
Under `sched_normal_discipline = "fair"`, in the `2-medium` case of `inversion.bench` the high thread ran 31 ms after the `Mutex` was handed to it, at the median, and 6 ms after it in `2-medium-boost-mid`. In a queue of three threads that never stop, making one of them five times heavier moved what the two others were owed by 54 to 119 ms of virtual time.

**Cause**
A lag is virtual time: how far the queue's mean is ahead of the thread. What it stands for is service, and that is the lag times the weight. A heavy thread's virtual time runs slowly, so 7 ms of it are much more CPU time than 7 ms of a light thread's.

Fair recorded the lag when a thread left the queue and placed it with the same number when it came back. Between the two the weight may change: `Scheduler::Pi::common()` takes a thread out, changes its weight and puts it back, at every boost and at every hand-off. The number stayed and its meaning changed.

The lags of a queue, each times its weight, add up to zero. That is what the mean is. So service given to one thread by a change of units is taken from the others. In the traced round of `2-medium`:

| time, ms | event | low thread | high thread |
|---|---|---|---|
| 0.00 | the high thread asks for the `Mutex` | weight 0.197, lag +7.1 | weight 5.07, lag +0.2 |
| 0.04 | the low one inherits its weight | weight 5.27, lag +7.1, 27 times the service | lag -5.1 |
| 0.05 | the high thread parks | | and takes -5.1 along |
| 433 | it is handed the `Mutex` | | owes, so it may not run |
| 472 | it is owed service again | | runs |

Now the low thread is placed with +0.27 at 0.04 ms, and the high one keeps its +0.2.

**Change**
The service is what is kept, so it is what is recorded. Before, in `Fair::update_vlag()`:

```cpp
    auto const limit =
        to_virtual_time(object.m_timeslice.length(), object.weight()) * MAX_LAG_REQUESTS;
    object.m_fair.vlag =
        std::clamp(runtime.queue<Discipline::Normal>().lag_of(object), -limit, limit);
```

After:

```cpp
    auto const limit = weighted_offset(object.m_timeslice.length() * MAX_LAG_REQUESTS, MID_WEIGHT);
    auto const lag = runtime.queue<Discipline::Normal>().lag_of(object);
    object.m_fair.owed = std::clamp(weighted_offset(lag, object.weight()), -limit, limit);
```

The placement divides by the weight the thread has by then. `placement_lag()` also makes up for the mean moving toward the thread that joins, and with the service in hand both parts are one division each:

```cpp
    return SchedDuration((service / weight + service / present).floor());
```

At an unchanged weight that is the number it was. The type says which of the two a value is: a `WeightedTime` cannot be placed as a lag.

The bound no longer depends on the weight: a request is one slice of service whatever the thread weighs.

Set aside:

| option | why not |
|---|---|
| Scale the lag by the old and the new weight in `Scheduler::Pi::common()` | A rule of one discipline in code that all share |
| Scale it on `EnqueueOptions::Restore` in `Fair::enqueue_thread()` | Needs the old weight kept beside the lag, and misses a thread that is parked when its weight changes: that one is in no queue and is not restored |

**Reference**
Linux `reweight_entity()` and `rescale_entity()` (`kernel/sched/fair.c`, local checkout at `62cc90241548`): `se->vlag = div64_long(se->vlag * old_weight, weight)`, for an entity that is queued or not. The comment there proves that the weighted mean does not move then. Linux keeps the lag and scales it at each change; here the service is kept and there is nothing to scale. `rescale_entity()` scales the deadline too, which is not done here yet (item 4 of `docs/repairs/261216/kernel-task-sched.md`).

**Verification**
- Build: `out/rr` and `out/fair` build with no warning. clang-tidy reports nothing on the lines changed.
- `FairLag` tests under Fair, before and after:

| test | before | after |
|---|---|---|
| `AChangeOfWeightCostsNobodyElse`, a waiting thread | 10 of 10 changes wrong | 0 of 10 |
| the same, the running thread | 10 of 10 | 0 of 10 |
| `AParkedThreadIsOwedTheSameAtAnotherWeight` | owed 31 to 39 ms and the same once five times heavier, 6 of 6 wrong | owed 7.5 to 7.8 ms, within 0.02 ms of what that service is at the new weight, 0 of 6 wrong |

- `boot_check` with tests: round-robin 143 ktests passed, 0 failed, 28 skipped, Fair 152 passed, 0 failed, 19 skipped; both 186 host tests passed, dbg and rel booted.
- `inversion.bench` under Fair, three boots of each build side by side, 30 rows a case (`docs/perf/261215/priority-inversion.md`, stage 6): `h handoff` goes from 33.7 to 0.11 ms at the median in `2-medium` and from 9.17 to 0.13 in `2-medium-boost-mid`. 13 of 210 rows are still 1.1 to 2.2 ms: the high thread owes what it ran before it parked, tens of microseconds, and the alarm that ends the wait is about a millisecond late in the emulator.
- `waitkey.bench` under Fair does not move (`docs/perf/261218/wait-queue-key.md`), nor does `switch.bench`, 15.1 us and 15.2 a yield.
- With no change of weight a placement gives the number it gave before, but with two divisions where it had one. What that costs was not measured on its own.
- Not measured: hardware, a machine with more than one NUMA node, a long stress run.
- Not tested: the bound, as before. No run was checked for reaching it.

**Deliberately not done**
- **The deadline of a thread whose weight changes.** It still gets a fresh request at every change. Item 4 of `docs/repairs/261216/kernel-task-sched.md`.
- **A reschedule after a change of weight.** Item 3 there.

**How it was found**
By the entry above: letting the running thread compete in the pick made the hand-off of one benchmark case 300 times longer, and a trace of every pick, removal and placement led to the one moment at which the high thread's lag fell without it having run. A scratch build that scaled the lag at that place removed the wait before anything was designed.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why does a change of one thread's weight move the lags of threads that did nothing?
- Why is a thread that is parked when its weight changes covered here, and would not be by scaling the lag where the thread is put back?
- Why does the bound of two requests not need the weight any more?

## Fair goes on with the request of a thread it places again without a sleep (2026-12-22)

**Files**
- `kernel/kernel/task/fair.cpp` — `Fair::resume_request()`, chosen by `EnqueueOptions::Restore` in `Fair::adjust_vlag()`; `Fair::update_vlag()` records what is left of the request
- `kernel/include/ours/task/scheduler_state.hpp` — `FairState::request_left`
- `kernel/tests/fair_request_test.cpp` — two tests
- `docs/repairs/261216/kernel-task-sched.md` — item 4 is gone; `docs/repairs/261222/kernel-task-sched.md` — item 1, the same for a thread that changes its CPU

**Symptom**
Under `sched_normal_discipline = "fair"`, a thread given the priority it already had came back with another deadline: with 72.1 ms of virtual time left of its request before, it had 78.4 after, a whole one. The same happens at every boost and every hand-off of a `Mutex`, and when a pick has to wait for the PI lock of the thread it chose.

**Cause**
Fair picks the earliest deadline among the threads that are owed service, and a request ends at the deadline. So a later deadline is a lost place. `Scheduler::Pi::common()` and `Scheduler::pick_and_lock_next_thread()` take a thread out of its queue with `DequeueOptions::Save` and put it back with `EnqueueOptions::Restore`, which says that the thread never slept. Fair read neither, and started a request at every placement. That is right for a thread that wakes, and wrong for one that was only moved.

**Change**
What is left of the request is recorded when a thread leaves the queue, beside what it is owed and in the same unit, service (`Fair::update_vlag()`):

```cpp
    object.m_fair.request_left =
        weighted_offset(object.m_fair.vdeadline - object.m_fair.vruntime, object.weight());
```

The placement goes on with it if the thread is restored (`Fair::adjust_vlag()`). Before:

```cpp
    ctx.m_fair.vruntime = ideal_vruntime - vlag;
    start_request(ctx);
```

After:

```cpp
    ctx.m_fair.vruntime = ideal_vruntime - vlag;
    if (!!(options & EnqueueOptions::Restore)) {
        resume_request(ctx);
    } else {
        start_request(ctx);
    }
```

A request with 72.0 ms of virtual time left at the default priority, 58.8 ms of CPU time:

| the thread | before: left, virtual | after: left, virtual | after: left, CPU time |
|---|---|---|---|
| is given the same priority | 78.4 ms | 72.0 ms | 58.8 ms |
| becomes five times heavier | 15.5 ms | 14.2 ms | 58.8 ms |
| sleeps and wakes | 78.4 ms | 78.4 ms | 64 ms |

A change of weight changes the virtual time that is left and not the CPU time.

Set aside:

| option | why not |
|---|---|
| Keep the deadline relative to the virtual time, as item 4 proposed | Virtual time stands for another amount of service at another weight. The lag had that defect until the entry above |
| Go on with the request at every placement but a wakeup | It would cover a thread that changes its CPU too, which is a change of its own to measure. Recorded as item 1 of `docs/repairs/261222/kernel-task-sched.md` |

**Reference**
Linux (`kernel/sched/fair.c`, local checkout at `62cc90241548`): `reweight_entity()` keeps the deadline of a queued entity relative to the weighted mean, scales it by the old and the new weight (`rescale_entity()`) and adds the mean again. With the lag scaled the same way, that leaves as much of the request as here. `dequeue_entity()` marks the deadline as relative for every dequeue that is not a sleep, and `place_entity()` then restores it (`PLACE_REL_DEADLINE`).

**Verification**
- Build: `out/rr` and `out/fair` build with no warning. clang-tidy reports nothing on the lines changed.
- `FairRequest` tests under Fair, before and after:

| test | before | after |
|---|---|---|
| `AChangeOfWeightKeepsTheRequest`, a waiting thread | 10 of 10 had another request | 0 of 10 |
| the same, the running thread | 10 of 10 | 0 of 10 |
| `ASleepEndsTheRequest` | passes | passes |

- The second test guards the other side: with a placement that always goes on with the request it fails, a thread waking with 15 ms left of 78.
- `boot_check` with tests: round-robin 143 ktests passed, 0 failed, 30 skipped, Fair 154 passed, 0 failed, 19 skipped; both 186 host tests passed, dbg and rel booted to the end. The check still fails on this commit, as on the one before it: since `5e7ed52a1` it asks the rel image for `counters_checks: passed` and `syscall_contract: passed`, and the components that print them are not committed. The seven other lines it asks for came.
- `inversion.bench` and `waitkey.bench` under Fair do not move (`docs/perf/261215/priority-inversion.md`, stage 7; `docs/perf/261218/wait-queue-key.md`): this is a correction and not a speed-up. No bench here changes a thread's weight many times within a request, which is where it would show.
- `switch.bench` under Fair, eight boots of each build one at a time: 19.3 us a yield before and 19.8 after at the median, the new build slower in four pairs and faster in four. The machine code of the functions a yield runs is the same but for the offsets of fields.
- Not measured: hardware, a machine with more than one NUMA node, a long stress run.
- Not tested on its own: `Scheduler::pick_and_lock_next_thread()`, whose round trip uses the same pair and is taken only when another CPU holds the PI lock at that moment.

**Deliberately not done**
- **A thread that changes its CPU.** It still starts a request there. Item 1 of `docs/repairs/261222/kernel-task-sched.md`.
- **A reschedule after a change of weight.** Item 3 of `docs/repairs/261216/kernel-task-sched.md`.

**How it was found**
By reading what Fair does with `Save` and `Restore` when round-robin's half was fixed (`docs/changes/261217/kernel-task-sched.md`).

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why does a thread lose its place when its deadline moves out, though what it is owed has not changed?
- Why is what is left of a request kept as service, when the deadline itself is virtual time?
- Why does a thread that slept start a new request, and one whose weight changed not?

## Fair says whether a change of profile reschedules, and does not ask the owner of a contended lock for its debt (2026-12-22)

**Files**
- `kernel/kernel/task/fair.cpp` — `Fair::profile_changed_preempt()`; `Fair::take_owed()` and `Fair::collect_debt()`, the debt set aside; `Fair::owed_limit()`
- `kernel/include/ours/task/scheduler_state.hpp` — `FairState::debt_aside`
- `kernel/kernel/task/scheduler_pi.cpp` — `Scheduler::Pi::common()` brings the clock up to now first, and passes the old profile on
- `kernel/include/ours/task/schedule.hpp`, `kernel/include/ours/task/rr.hpp`, `kernel/kernel/task/rr.cpp` — `profile_changed_preempt()` takes the old profile; round-robin still answers no
- `kernel/tests/fair_profile_test.cpp`, `kernel/tests/fair_debt_test.cpp` — ten tests; `kernel/tests/pi_chain_test.cpp`, `kernel/tests/fair_lag_test.cpp`, `kernel/tests/fair_request_test.cpp` — expectations
- `benches/kernel/sched/inversion_bench.cpp` — two cases where the high thread asks from another CPU, and two metrics
- `.agents/skills/kernel-design/references/task.md` — the rules
- `docs/repairs/261216/kernel-task-sched.md` — item 3 is gone; `docs/repairs/261222/kernel-task-sched.md` — item 2, what is left

**Symptom**
Under `sched_normal_discipline = "fair"`, a thread asks for a `Mutex` from one CPU, and the owner waits for its turn on another. The owner inherits the weight and goes on waiting: 37.7 ms at the median with one other thread on its CPU, 55.3 with two, up to 127 (`docs/perf/261215/priority-inversion.md`, stage 8).

**Cause**
Three things, each enough to keep the owner waiting:

| | what happened |
|---|---|
| nobody asked | `Scheduler::Pi::common()` asks the discipline whether a change of profile reschedules, and Fair had no answer, which counts as no |
| the clock stood | The change was made at the CPU's last scheduling event, up to a slice ago, as a CPU takes no tick while a thread runs. What the running thread had run since was charged later, at the weights after the change |
| the owner owed | A thread that has had more than its share is not picked until the others have caught up. With the first two put right the owner had to pay before it ran, and the thread that waited for it, which owes nothing, waited too |

**Change**
Fair answers by the pick it would make now. It asks for the running thread when it got lighter, and for a waiting one when it got heavier:

```cpp
    auto const weight = thread->scheduler_state().weight();
    if (thread == curr) {
        return weight < old.weight && evaluate_next_thread(runtime, curr) != curr;
    }
    return weight > old.weight && evaluate_next_thread(runtime, curr) == thread;
```

The old profile is a new argument, which the repair item did not have. A running thread keeps the CPU to the end of its request though it owes by then, so a pick made in the middle can name another thread. Asked after every change, the owner of a lock would lose the CPU at the moment it is hurried on.

`Scheduler::Pi::common()` calls `update_runtime()` before it takes the thread out of its queue.

The debt is the user's decision of 2026-12-22, run first and pay later. While a thread inherits weight, a placement moves what it owes into `FairState::debt_aside` and places it as one that owes nothing. The first placement after the last waiter is gone asks for it again, up to two requests, 128 ms. A thread that is owed service keeps that. An owner that owes 32 ms, with a slice of 64:

| | before | after |
|---|---|---|
| a heavier thread asks for its `Mutex` | goes on waiting, 62 ms | runs, 0.2 ms after |
| it lets go | owes nothing | owes 31.8 ms, and the other thread has the CPU again |

One case needed more. The thread that waits may be of the owner's own CPU, and the only other one there. A release takes the weight back before it wakes the waiter, so the owner is alone in its queue at that moment, and a thread alone owes nothing to anybody. The debt was lost there and the owner ran on, though it owed the very thread that woke a moment later. So a thread that is alone keeps its debt aside, and `Fair::enqueue_thread()` asks the running thread for it when another is queued (`Fair::collect_debt()`).

Set aside:

| option | why not |
|---|---|
| The owner pays first | Measured on a prototype: it still waited 40 and 47 ms at the median |
| The debt is forgiven | As fast, but a thread that takes contended locks would have more than its share for good |
| Yes whenever the pick is not the running thread | Ends the running thread's request at a change that puts nobody ahead |

**Reference**
Linux (`kernel/sched/`, local checkout at `62cc90241548`): `rt_mutex_setprio()` calls `update_rq_clock()` before the round trip and passes the old priority to the class. `prio_changed_fair()` reschedules a running task only if its priority fell, and asks `wakeup_preempt()` about a queued one. Linux sets no debt aside, as a boost there moves the task to a real-time class, which has none.

**Verification**
- Build: `out/rr` and `out/fair` build with no new warning. clang-tidy reports nothing on the lines changed.
- `boot_check` with tests: round-robin 167 ktests passed, 0 failed, 40 skipped, Fair 188 passed, 0 failed, 19 skipped; both 198 host tests passed, dbg and rel booted to the end.
- `FairProfile` and `FairDebt` under Fair, before and after:

| test | before | after |
|---|---|---|
| a waiting thread made heavier runs at once; the running one made lighter gives way | no reschedule | pass |
| the time before a change counts at the old weight | the debt is 0 us | 9.5 ms |
| `AnOwnerThatOwesRunsAtOnce` | 62 to 63 ms | 0.2 to 0.3 ms |
| `TheOwnerPaysOnceItLetsGo` | owes 0 | 31.8 ms of 32.1 |
| `AnOwnerThatWakesOwingRunsAtOnce` | 20 to 22 ms | under 0.2 ms |
| `TheOwnerPaysAWaiterOfItsCpu`, from the release to the waiter running | 0.07 ms | 0.05 ms, and 1.4 ms without `collect_debt()` |

- Each of these faults, put in on purpose, fails a test: the running thread asked whichever way its weight went; the clock left where it stood; a waiting thread not weighed; the debt never asked for; the debt set aside at a change of profile only, and not at a wakeup; nobody asked for the debt when a thread is queued; the caller answering for the discipline.
- `inversion.bench` under Fair: the owner runs 0.25 ms after it is asked where it took 37.7, and 0.27 where it took 55.3. Round-robin does not move.
- `waitkey.bench`, the cost of a hand-off on one CPU: 32.7 to 35.4 us under Fair, 26.2 to 27.8 under round-robin, within the spread but the same way in every boot. Without `collect_debt()` it was 46 to 51 under Fair, by boot. `switch.bench`: 19.7 to 19.5 us a yield, 11.0 and 11.0.
- `PiResched.OnlyADisciplineThatAsksGetsAReschedule` failed once under Fair, with clang-tidy running beside it: 7 reschedules for 32 changes where 4 were allowed. It took the changes to come within a fraction of a slice, which a busy host does not grant. It now judges the round with the fewest of four.
- Not measured: hardware, a machine with more than one NUMA node, a long stress run.

**Deliberately not done**
- **An owner that is asked for and does not win the pick at once.** 8 of 60 rounds took 4 to 15 ms. Item 2 of `docs/repairs/261222/kernel-task-sched.md`.
- **A debt past two requests.** It is forgiven, as every lag is past that.
- **Round-robin.** It answers no, and an owner there waits for its turn as before.

**How it was found**
Item 3 of `docs/repairs/261216/kernel-task-sched.md` named the missing answer. The clock and the debt showed when the bench did not move with it. The debt lost at a release showed as 10 us more a hand-off in `waitkey.bench`: a build without the debt set aside did not have them.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
- Why must the clock be brought up to now before the weight changes, and not after?
- Why is the running thread asked about only when it got lighter?
- Why can a thread that is alone on its CPU owe nothing, and where is its debt until another comes?

## The PI chain tests take their locks the way the kernel does, and no longer fail when another CPU holds one (2026-12-22)

**Files**
- `kernel/tests/pi_chain_test.cpp` — `build()` waits until each parked thread is off its CPU; `take_both()` and the two edge operations start again when told to back off

**Symptom**
`ktest sel=PiPropagate.*` failed in 6 of about 85 runs with a time slice of 64 ms, and in 7 of about 107 with one of 8 ms. Most said `take_first(owner_lock, token) is false: the runner's PI lock is free`. Two ended in a panic, `Assertion failed on m_owner != nullptr`, after every figure of the chain was off by the first waiter's weight.

**Cause**
The tests tried each lock once and took an answer of "back off" to mean that the kernel had left a lock held. Another CPU holds a thread's PI lock rightly, for a moment, in three cases the tests run into:

1. A thread that parks is in its queue before it is off its CPU, and the thread switched to releases its PI lock. `build()` waited for the first and not the second.
2. A CPU that switches to a thread takes the thread's PI lock. The runner had only just been resumed.
3. A CPU that reschedules takes the lock of the thread it runs, and the weight the test itself hands the runner asks for that.

`ChainSpinLock::acquire_in_chain()` answers "back off" whenever the holder's token is older. That is the ordinary answer to a contended lock and not a fault. The panic followed from the first failure: the step that names a queue's owner did nothing, the test went on, and the step that takes the owner back found none.

**Change**
`build()` takes and releases each parked thread's PI lock, which waits for the switch. The edge operations and the runner's test do what `Mutex` and `OwnedWaitQueue` do: wait for the first lock whoever holds it, and on "back off" from a later one release all and start again under the same token, which is then the older one.

```cpp
first.acquire_first_in_chain(token);
while (second.acquire_in_chain(token) != Result::Ok) {
    first.release();
    first.acquire_first_in_chain(token);
}
```

Rejected: a longer sleep before the locks are taken, which makes the window smaller and does not close it.

**Reference**
None, this project's own test. The loop is Zircon's `ChainLockTransaction` in small (`zircon/kernel/lib/kconcurrent/include/lib/kconcurrent/chainlock_transaction.h`).

**Verification**
- `ktest sel=PiPropagate.*:PiChain.*` 120 times in three boots at once: 120 passed.
- `clang-tidy` reports nothing on the changed lines; `boot_check.py` as in the next entry, which was in the same tree.

**Deliberately not done**
The walks of the `PiChain` tests still take their first lock with one try. Their threads are parked and off their CPUs once `build()` returns, so nothing holds those locks.

**How it was found**
One of two boots of `ktest sel=all` before the commit of the slice panicked. The first line that was off said that the first waiter's weight had not reached the owner, and the step before it, which logs nothing when it cannot lock, had not named one. The rate was then taken on both slices, to see that the slice is not the cause.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why can a thread be in a wait queue while its PI lock is still held?
2. Why does starting again under the same token end, where a new token might not?
3. Why did a lock that was busy for a moment end in a panic?

## A thread's time slice is 8 ms and not 64 (2026-12-22)

**Files**
- `kernel/include/ours/task/scheduler_common.hpp` — `scheduling_period()` counts in `MIN_SCHED_GRANULARITY`; `SCHED_GRANULARITY` is gone; a `static_assert` ties the period to `TARGETED_LATENCY`
- `kernel/include/ours/task/scheduler_state.hpp`, `kernel/tests/scheduler_test_access.hpp` — a test can give a thread a slice of its own (`set_slice()`, `LONG_SLICE`)
- `kernel/tests/fair_{profile,debt,pick,lag,request}_test.cpp`, `rr_place_test.cpp`, `pi_chain_test.cpp` — the threads whose turns are timed have `LONG_SLICE`; `FairRequest.AThreadAsksForAPeriodUnlessToldOtherwise` is new
- `kernel/tests/wait_queue_key_test.cpp` — light waiters, and a gap between their keys worked out at compile time
- `kernel/tests/timer_test.cpp` — no slice ends in a hold-off trial but the one it asks for
- `benches/kernel/sched/slice_bench.cpp` — new, `slice.bench`; `inversion_bench.cpp`, `steal_bench.cpp`, `steal_test.cpp` — comments

**Symptom**
Threads that share a CPU took turns of 64 ms. With four of them the longest wait for a turn was 327 ms at the median of 15 rounds, with eight 655 ms (`slice.bench`).

**Cause**
The period is a number of granularity units: 8 ms are 8 units of 1 ms. The unit was given the value of the whole:

```text
MIN_SCHED_GRANULARITY   = 1 ms                      defined, used only to count the units
TARGETED_LATENCY        = 8 ms
SCHEDULING_PERIOD_GRANS = 8 ms / 1 ms = 8
SCHED_GRANULARITY       = TARGETED_LATENCY          the mistake: 8 ms, not 1
scheduling_period()     = 8 ms * 8    = 64 ms
```

Two constants that read alike, "the granularity" and "the latency it adds up to", have one type, so the compiler takes either. Nothing failed, because a scheduler is right at any slice; it is only slow to answer. And every number that was measured afterwards (test bounds, bench windows) was measured at 64 ms and fitted it, so each made the mistake look more like a decision.

**Change**
Before:

```cpp
constexpr SchedDuration SCHED_GRANULARITY = to_sched_duration(TARGETED_LATENCY);

constexpr auto scheduling_period() -> SchedDuration {
    return SCHED_GRANULARITY * static_cast<i64>(SCHEDULING_PERIOD_GRANS);
}
```

After:

```cpp
constexpr auto scheduling_period() -> SchedDuration {
    return to_sched_duration(MIN_SCHED_GRANULARITY) * static_cast<i64>(SCHEDULING_PERIOD_GRANS);
}

static_assert(scheduling_period() == to_sched_duration(TARGETED_LATENCY),
              "a scheduling period is not the targeted latency");
```

What the period decides, and so what else is an eighth of what it was:

| what | before | after |
|---|---|---|
| a turn, under Fair and under round-robin | 64 ms | 8 ms |
| the most a thread can owe or be owed under Fair, two requests | 128 ms | 16 ms |
| how far eight priority levels move a waiter forward in a wait queue | 63 ms | 7.9 ms |

The tests that broke had measured the rules of a turn (who runs next, what is left of a request) against bounds that only a 64 ms turn is far enough from. The rules do not depend on the length, so those threads get a slice of 64 ms of their own, and the length has one test. Rejected: scaling the bounds to an eighth, which puts them at the few milliseconds by which a timer is late on this host.

The timer test failed for a reason of its own. A trial sets the CPU's preemption deadline in timer A's callback, to have the slice end just then. If the thread's real slice ended in the same pass, the interrupt's exit rescheduled and that set a new deadline over the trial's. A slice of 8 ms ends in a 3 ms trial far more often than one of 64. The trial now moves the real end out of its way first.

**Reference**
Linux `sysctl_sched_base_slice` (`kernel/sched/fair.c`): 0.7 ms times 1 + log2 of the number of CPUs, at most 2.8 ms, and also one length for every thread, under EEVDF. Zircon `SchedDefaultFairPeriod` (`zircon/kernel/include/kernel/scheduler_state.h`), 10 ms, and `kMinimumFairCapacity` (`scheduler.h`), 1 ms.

**Verification**
- The `static_assert` with the old expression: does not compile.
- `slice.bench` and three others, 64 ms against 8 from one tree, three boots each: `docs/perf/261222/sched-slice.md`. The longest wait of four threads 326 to 39.5 ms, the throughput within the noise.
- Faults put in on purpose: a default slice twice as long fails `FairRequest.AThreadAsksForAPeriodUnlessToldOtherwise`; a key that ignores the weight fails two of the `WaitKey` tests.
- The hold-off test: 30 of 30 runs at 8 ms, where 6 of 14 had failed; with the hold-off taken out of the kernel (`docs/changes/261222/kernel-time.md`) it fails 3 of 3.
- The locks, the wait queues, priority inheritance and stealing (`MutexStress`, `RwLockStress`, `OverrideStress`, `Steal`, `Pi*`, `Mutex*`, `WaitKey`): 38 tests, six times in one boot, no failure.
- `ktest sel=all` in shuffled orders, five boots under Fair and one under round-robin: no failure but the timer test above, before its fix, and `FairPick` in some orders, which fail at 64 ms as well (`docs/repairs/261222/kernel-task-sched.md` item 4).
- `boot_check.py`, both images. Fair: host tests 198 passed, `ktest` 189 passed, 19 skipped. Round-robin: 198 passed, `ktest` 167 passed, 41 skipped. `clang-tidy` reports nothing on the changed lines.
- In the main checkout after the merge, one `ktest` run of two under round-robin ended in a double fault: a kernel stack that ran out. Stacks come as near to their end at 64 ms (`docs/repairs/261222/mm.md` item 1).

**Deliberately not done**
- Round-robin was not measured. It is out of the scheduler work's scope by the user's decision of 2026-12-22; it is built and its tests pass.
- A slice that depends on the weight or on how many threads there are. Under Fair the weight decides how often a thread has its turn, not how long it is.
- The skip of `Preempt.SlicesEndAtTheDeadline` stays: its item asks for round-robin as well (`docs/repairs/261107/preempt-bounds.md`).
- A length for the wait queue's key apart from the slice.

**How it was found**
By reading, on 2026-09-17, when the constants were moved into this header (item 1 of `docs/repairs/260917/kernel-task-sched.md`, now deleted). It was left for a change of its own because it alters how every thread is scheduled.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why does the longest wait fall by eight and the mean lateness of a thread that sleeps not?
2. Why does the slice's length change who is served first in a `Mutex`'s queue?
3. Why were the tests given a longer slice and not smaller bounds?

## The PiResched test starts each round from a known state, and no longer fails when its CPU stands still (2026-12-22)

**Files**
- `kernel/tests/pi_chain_test.cpp` — `PiResched.OnlyADisciplineThatAsksGetsAReschedule` waits until the running thread is owed 8 ms, and then expects no reschedule under either discipline

**Symptom**
Under Fair, `ktest sel=PiResched.*` failed in 8 of 1400 runs: `few changes of profile put the waiting thread ahead`, with 5 to 15 reschedules asked for in the best of four rounds where 4 were allowed. A single round had up to 16.

**Cause**
The test was wrong, not the kernel. Two threads share CPU 1, and CPU 0 changes their weights 32 times. The test took the first yes to switch the thread that is owed service in, after which the later changes would get a no. That needs two things that nothing gives it:

1. CPU 1 has to act at once. Each change was recorded with the arrival of the IPI and the pick on CPU 1. In four of six failures the first IPI took 0.25 to 0.53 ms to arrive, or did not arrive while the test ran. A whole round takes 0.1 to 0.2 ms, so the owed thread was still waiting at each change, and each got a yes, rightly. CPU 1 is an emulated CPU, and the likely reason is that the host did not run it.
2. One of the two has to be clearly owed. In the other two failures CPU 1 mostly answered within some tens of microseconds, but the threads were level to within some tens of microseconds. Every change moves what they are owed, so the thread to run did change, over and over.

The best of four rounds, which was the answer to the first failure of this kind (Verification of "Fair says whether a change of profile reschedules, and does not ask the owner of a contended lock for its debt" above), did not help: the four follow one another at once and can fall into the same pause.

**Change**
A round begins once the running thread is owed at least 8 ms of CPU time. No weight then puts the waiting thread ahead, so Fair says no to every change, as round-robin always does, and both are held to the same figure:

```cpp
// before, under Fair
EXPECT_LE(fewest, FAIR_RESCHEDULES, "few changes of profile put the waiting thread ahead");
// after, under both
EXPECT_EQ(judged, RESCHED_ROUNDS, "the running thread stays owed through enough rounds");
EXPECT_EQ(total, u64{0}, "no change of profile sends the spinners' CPU a reschedule");
```

Nothing in a round waits for CPU 1 any more. A round in which the CPU switched, or the running thread came to owe, is not judged and another one is tried, up to 16.

| option | why not |
|---|---|
| Allow more than 4 reschedules | A round in a pause has 16, and so does a rule that asks for every change that favours the waiting thread, which the test is there to catch |
| Rounds further apart | Fewer fall into one pause, and the level threads still fail |
| No request while one is pending | It changes the kernel to suit a test. The requests cost the sender an IPI each and no switch: of 55 in one failure CPU 1 took 2 |

**Reference**
None, this project's own test.

**Verification**
- The test 1200 times: 900 under Fair and 300 under round-robin, no failure. Every round asked for 0 reschedules, and every first round was judged.
- A fault put in on purpose, `Scheduler::Pi::common()` asking for a reschedule whenever a ready thread got heavier: fails 20 of 20, with 8 in each round.
- `./ours test`, both images. Fair: host tests 198 passed, `ktest` 195 passed, 19 skipped. Round-robin: 198 passed, `ktest` 173 passed, 41 skipped. `clang-tidy` reports nothing on the changed lines.
- Not measured: that the host is what stops CPU 1, and hardware.

**Deliberately not done**
- When Fair says yes is not checked here any more. `FairProfile` does that, one change at a time (`kernel/tests/fair_profile_test.cpp`).
- Under Fair the test takes 70 ms, most of it spent waiting for a turn to begin.

**How it was found**
The rate first, on the committed code, to see that it was not the measuring. Then a lock-free record of every change (the lag of both threads, the answer), every IPI that arrived on CPU 1 and every pick there, printed only by a run that failed. 55 requests against 2 IPIs and one switch said that CPU 1 was not acting. A failure with 25 IPIs and 18 switches said that this was not the only reason.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why can 55 requests for a reschedule end in two interrupts?
2. Why does no change of weight put the waiting thread ahead while the running one is owed service?
3. Why did taking the best of four rounds not help?

## A wake can no longer queue a thread on a CPU that stopped taking threads (2026-12-22)

**Files**
- `kernel/include/ours/task/scheduler.hpp` — `Scheduler::with_target_rq()` and `with_thread_rq()`, the two ways to a remote run queue
- `kernel/kernel/task/scheduler.cpp` — wake-up, hand-over, steal fallback and deactivate place through `with_target_rq()`; `do_unpark_thread()` expects the lock held; `with_target_scheduler` removed
- `kernel/kernel/task/scheduler_pi.cpp` — the priority walk uses `with_thread_rq()`
- `kernel/tests/wake_place_test.cpp` — `WakePlace.*`

**Symptom**
A thread woken as its CPU went offline was left Ready on a queue nothing serves until the CPU came back. Reproduced by `WakePlace.AWakeLeavesACpuThatStoppedTakingThreads` before the change.

**Cause**
The CPU is selected from the Active mask without a lock, and `deactivate()` clears Active and drains its queue under the run queue lock, once. Only a test of Active made under that same lock can tell whether the insert comes before the drain. The paths that move threads made it; the wake-up path, written earlier, took the lock and inserted. The cause under that is that each caller opened its own way to a remote queue, so the check was each caller's to remember.

**Change**
One function per question a caller can have: "place this thread" (`with_target_rq()`) and "act where this thread is" (`with_thread_rq()`). Both lock, check, and retry. `with_target_rq()` takes the first candidate from the caller, so `UnparkOptions::ThisCpu` is a preference that an inactive CPU refuses.

When no active CPU may run the thread (all allowed CPUs going offline, or none active yet), it is queued where it was first put. The old helper spun for ever in that case (260903 scheduler item 6).

The design sketched a returned guard; a callback was kept because `Guard` cannot be returned and the existing helper already had this shape.

**Reference**
Zircon `Scheduler::UnblockCommon()` (the retry on `IsSchedulerActiveLocked()`), Linux `task_rq_lock()` (the re-check of the CPU and of a move in progress).

**Verification**
`WakePlace.*` failed 1 of 2 before and passes after. `./ours test`: dbg 48 passed / 5 skipped, rel 46 / 8, host 198, ktest 176 / 40 skipped, 0 failed. clang-tidy reports nothing in the changed files. The window itself was not raced: the test holds it open with `set_active(false)`.

**Deliberately not done**
`set_cpu_affinity()` and `migrate_thread()` (item 25) are not wired to the new functions; that is a later step of `.agents/tasks/sched-core/`. No discipline implements `select_target_cpu`; one that answered an inactive CPU every time would make `with_target_rq()` loop, as it would have looped the old helper.

**How it was found**
By reading, during a review of the scheduler (`.agents/tasks/sched-core/DESIGN.md`).

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why must Active be tested under the run queue lock and not only when the CPU is selected?
2. Why does `with_target_rq()` terminate when every allowed CPU is inactive?
3. Why does `with_thread_rq()` release the lock before trying again when the thread is Migrating?

## Narrowing a hard affinity now moves the thread (2026-12-23)

**Files**
- `kernel/kernel/task/scheduler.cpp` — `set_cpu_affinity()` under the PI lock; `migrate_thread()` and `finish_transition()` written; `reschedule_common()` lists a misplaced running thread and `complete_context_switch()` places it
- `kernel/include/ours/task/scheduler.hpp` — `is_misplaced()` and the three contracts
- `kernel/tests/affinity_test.cpp` — `Affinity.*`

**Symptom**
A thread queued or running on a CPU its new hard affinity excluded stayed and ran there; `Thread::Current::migrate_to()` did nothing. An idle CPU that went looking for work could take a queued one, which hid it. `Affinity.*` failed 3 of 3 before.

**Cause**
`migrate_thread()` was a stub, and the mask was installed under no lock, so nothing ordered it against a wake, a block or a move.

**Change**
The mask is installed under the thread's PI lock, which holds off wake and block. A queued thread is moved at once through `with_thread_rq()` and `with_target_rq()`. A running one cannot be queued elsewhere while it is on its stack: its CPU is asked to reschedule, takes it off its queue and lists it in `m_migrating_threads`, and places it after the switch. The list is the scaffolding that was already there, with `finish_transition()` as the placing step.

A thread picked and waiting for the PI lock held here is in no queue; its CPU is asked to reschedule, which it sees after the switch.

A nomination by directed yield is cleared when the nominated thread is moved away.

**Reference**
Linux `affine_move_task()` and `migration_cpu_stop()`: the queued thread is moved by the caller, the running one by its own CPU.

**Verification**
`Affinity.*` passes. `./ours test`: dbg 48 passed / 5 skipped, rel 46 / 8, host 198, ktest 179 / 40 skipped, 0 failed. The same on a `sched_normal_discipline="fair"` build, ktest 201 / 18 skipped, 0 failed. clang-tidy reports nothing in the changed files. Not raced: a new mask during a `steal()` or `deactivate()` move, and during a pick that waits for a PI lock.

**Deliberately not done**
A soft affinity moves nothing. `set_cpu_affinity()` returns before a thread running on another CPU has left it. `Placement` (the rest of S2) waits for a decision: the disciplines, Fair included, write the queue state it was to replace.

**How it was found**
Repair item 25, by reading.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why can a queued thread be moved by the caller and a running one only by its own CPU?
2. Why is the list needed, when the thread's Migrating state says it left?
3. What keeps another CPU from running the thread before its stack is free?

## A thread's placement is one value (2026-12-23)

**Files**
- `kernel/include/ours/task/scheduler_state.hpp` — `Placement` (state and CPU in one atomic) replaces `TransientState` and `m_curr_cpu`
- `kernel/include/ours/task/scheduler.hpp` — `with_thread_rq()` reads the two in one load
- `kernel/kernel/task/scheduler.cpp` — `activate_thread()`, `deactivate_thread()`, `put_prev_thread()`, `set_next_thread()` and `init_first_thread()` write it
- `kernel/tests/placement_test.cpp`, `scheduler_test_access.hpp` — `Placement.*`

**Symptom**
None seen. `with_thread_rq()` read the CPU and then the transient state, both plain fields: a move on another CPU between the two reads could leave it holding the old CPU's lock and believing the thread was still there.

**Cause**
Two fields, written under different run queue locks, read as if they were one.

**Change**
One `std::atomic<Placement::Value>`. A write that names a CPU, or moves a thread away from it, is made under that CPU's run queue lock, so holding the lock makes "at this CPU and not Migrating" stable. `OffQueue` and `Running` are recorded, which nothing did before. `enqueue_thread()` and `dequeue_thread()` write nothing: they re-place a thread where it is. `put_prev_thread()` asks the discipline whether the thread is still in its queue, so a delayed dequeue needs no state of its own. `Rescheduling` and `DequeueDelayed` are gone; nothing read them.

`RunQueueState::is_active()`, `on_enqueue()` and `on_dequeue()` stay: Fair and round-robin write them, and they are true of the running thread.

**Reference**
Linux keeps `p->on_rq`, `p->on_cpu` and `task_cpu()` apart and orders them with barriers; one value needs none.

**Verification**
`Placement.*` did not compile before and passes. `./ours test`: dbg 48 passed / 5 skipped, rel 46 / 8, host 198, ktest 182 / 40 skipped, 0 failed; on the Fair build ktest 204 / 18 skipped, 0 failed. clang-tidy reports nothing on changed lines. The torn read was not reproduced.

**Deliberately not done**
`Thread::State` still says Ready or Running. `curr_cpu` and `last_cpu` still start at 0.

**How it was found**
Reading `with_thread_rq()` while planning the replacement.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is a relaxed load enough in `with_thread_rq()`?
2. Why must `enqueue_thread()` not write the placement?
3. What is the placement of a thread that a pick has taken out of the queue to wait for its PI lock?

## The run queue guard charges; skip-clock is gone (2026-12-23)

**Files**
- `kernel/include/ours/task/scheduler.hpp` — `RunQueueGuard`; `with_target_rq()` / `with_thread_rq()` hand it to their caller; `Mode::Yield`
- `kernel/kernel/task/scheduler.cpp`, `scheduler_pi.cpp`, `scheduler_migrator.cpp` — every change of a queue is made under one
- `kernel/include/ours/task/sched_clock.hpp`, `sched_clock.cpp`, `schedule.hpp` — the skip flags, the request state machine and `SkipClock` removed
- `kernel/tests/charge_test.cpp`, `scheduler_test_access.hpp` — `Charge.*`

**Symptom**
A wake that found a reschedule already owed asked the next one not to read the clock. A thread that went on running until it enabled preemption was not charged for that time; the next thread was, and its slice came out shorter. `Charge.*` failed 3 of 3 on both builds before.

**Cause**
The clock was read by whichever operation remembered to, with flags to stop the second reading. A skip asked for at the wake lasted until the next reschedule, however far off.

**Change**
`RunQueueGuard` takes the lock and calls `update_runtime()`: it reads the clock and, through the discipline's `update_thread`, charges the running thread. `enqueue_thread()` and `dequeue_thread()` read nothing. A yield is made inside the reschedule's own guard, so it takes the lock once and not twice. `Scheduler::Current::yield_to_thread()` keeps a plain lock: it changes no queue.

Round-robin has no `update_thread`; it charges at its next queue operation, against the reading the guard took.

**Reference**
Linux `rq_lock()` with one `update_rq_clock()` per critical section, checked by `rq_clock_skip_update` for the same saving; the saving is dropped here.

**Verification**
`./ours test`: dbg 48 passed / 5 skipped, rel 46 / 8, host 198, ktest 183 / 40 skipped, 0 failed; on the Fair build ktest 205 / 18 skipped, 0 failed. clang-tidy reports nothing on changed lines. `switch.bench` under Fair on the dbg image, median of 5 runs: 20.0 µs a yield before, 15.0 µs after. Emulated, with lockdep on. A wake that preempts now reads the clock once more, which was not measured.

**Deliberately not done**
The guard does not collect the reschedule requests or send them after the unlock: that is S4's `preempt_if_needed`. A pick that lets go of the lock to wait for a PI lock does not charge again when it takes it back.

**How it was found**
Writing the test for F5.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why did the skipped reading charge the wrong thread and not merely charge late?
2. Why must `enqueue_thread()` not read the clock when a thread is re-placed after a weight change?
3. Why is a yield made inside `reschedule_common()`?
## Walks that do not park run as transactions, and a disown gives way (2026-12-22)

**Files**
- `kernel/include/ours/sync/chain_spin_lock.hpp` — the four forms `kconcurrent::ChainLockGuard` asks of a lock
- `kernel/kernel/task/owned_wait_queue.cpp` — `disown_all_queues()`, `wake_threads()`, `assign_owner()` and `override_thread_base_profile()` run under `until_done()`
- `kernel/kernel/task/thread.cpp` — `suspend_or_kill()` runs under `until_done()`
- `kernel/kernel/task/wait_queue_base.cpp` — `handle_timeout()` runs under `until_done()`
- `kernel/kernel/sync/mutex.cpp` — the contended release runs under `until_done()`
- `kernel/kernel/sync/BUILD.gn`, `kernel/kernel/task/BUILD.gn` — the dependency on `kconcurrent`, and its stale comment
- `kernel/tests/pi_chain_test.cpp` — `PiWake.ADisownGivesWayToAnOlderWalk`

**Symptom**
`disown_all_queues()` held the thread's PI lock and waited for each queue's lock with a Guard. An older walk holding the queue and wanting that PI lock waits for it, and both wait for ever. Latent: the function has no caller. Separately, `override_thread_base_profile()`, `suspend_or_kill()` and `handle_timeout()` drew a new token at every retry, so a retry never grew older than what it met.

**Cause**
Each site wrote its own retry loop, or none. A Guard cannot back off and cannot keep a token.

**Change**
Each site is one attempt given to `ChainLockTransaction::until_done()`, which keeps the token, saves and restores the CPU state, and waits between two attempts. A lock that is held by an older walk is `Action::Backoff`.

```cpp
// before
Guard<sync::ChainSpinLock, IrqSave> guard{thread->get_pi_lock()};
Guard<sync::ChainSpinLock, IrqSave> queue_guard{owq.get_lock()};
// after, inside an attempt
ChainGuard const guard{node_lock(*thread)};
ChainGuard queue_guard{node_lock(owq), ChainGuard::DEFER};
if (!queue_guard.acquire_or_backoff()) {
    return Transaction::Action::Backoff;
}
```

`disown_all_queues()` is one transaction a queue, so no attempt backs off after it has written.

| option | why not |
|---|---|
| One transaction for the whole drain, with `restart()` after each queue | An attempt would back off after writing earlier queues, which `until_done()` does not allow |
| Take every queue's lock before writing any | The list is what says which are held, and `reset_owner()` unlinks from it |

**Reference**
`zircon/kernel/kernel/owned_wait_queue.cc`, the transactions of `OwnedWaitQueue::WakeThreads()`, `AssignOwner()` and `DisownAllQueues()`.

**Verification**
- `PiWake.ADisownGivesWayToAnOlderWalk` failed before the change (the walk never got the PI lock in 2 s) and passes after it.
- `./ours test`, both images: host tests 199 passed, `ktest` 177 passed, 41 skipped.
- `ktest sel=all` with 8 CPUs: 177 passed, 41 skipped. With 1 CPU: 136 passed, 82 skipped. The boots also pass with 8 CPUs.
- `clang-tidy` reports nothing on the changed lines.
- Not measured: hardware, and the cost of saving the CPU state through the transaction.

**Deliberately not done**
- The two `park_and_assign_owner()` and `Mutex::take_or_park()` keep their own loops: a transaction has to be handed across a context switch first.
- `disown_all_queues()` still has no caller (`docs/repairs/261215/kernel-sync.md` item 3).
- The converted sites no longer tell lockdep about the locks they take, as the other walks already did not.
- `finalize()` is not called in `suspend_or_kill()` and `handle_timeout()`, whose locks are completed inside `try_unpark_thread()`.

**How it was found**
The deadlock was on record with item 3 of the repair list; the test reproduces it.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why does the disown back off on the queue's lock and not on the thread's PI lock?
2. What goes wrong if an attempt returns `Backoff` after it has written?
3. Why must no attempt switch threads before the next step of this work?

## The chain lock transaction meets `on_cpu` (2026-12-23)

**Files**
- `scheduler.cpp` — `switch_context()`, without `TransactionAcrossSwitch`
- `chain_lock_transaction.hpp` of `kconcurrent` — `set_aside()`, `put_back()`
- `chain_spin_lock.hpp`, `chain_spin_lock.cpp` — `sync_token()` removed
- `handoff_test.cpp`, `chain_lock_transaction_test.cpp`, `steal_test.cpp`

**Symptom**
The baseline and this branch each replaced how a reschedule meets PI locks: the one handed two of them across the switch under a reserved token, the other held none.

**Cause**
The two were made side by side from one base.

**Change**
The switch holds no PI lock. A thread that blocks lets its own go, sets its transaction aside, and after the switch puts it back and takes the lock again under the same token.

**Reference**
`docs/design/261222/chain-lock-transaction.md`, "Across a context switch".

**Verification**
In the merge commit.

**Deliberately not done**
The reserved tokens stay in `system/lib/concurrent`, which has its own tests. `AWalkBacksOffFromAThreadThatIsSwitchingOut` is replaced by `AWalkTakesTheLockOfAParkedThread`, as no switch can be held in the middle by a PI lock.

**How it was found**
Merging the baseline.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why may a transaction be set aside only with no chain lock held?
2. Why is it put back after the switch is completed, not before?
3. Which token does the lock a woken thread takes again carry?
