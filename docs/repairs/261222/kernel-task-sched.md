# kernel-task-sched outstanding repairs

## 1. Under Fair, a thread that changes its CPU starts a request anew

**Severity**
Low: under Fair only, which is not the default discipline, and only for a thread that is moved in the middle of a request. Its deadline moves out by what it had used of the request, at most one request.

**Symptom**
From reading, not seen in a run. A waiting thread that an idle CPU pulls to itself, or that is moved because its CPU goes offline, comes into the new queue with a whole request, though it had used a part of one. It then waits behind threads whose deadlines its own came before.

**Cause**
`Scheduler::deactivate_thread()` and `Scheduler::activate_thread()` move a thread with `EnqueueOptions::Migrated` and without `Restore`. `Fair::adjust_vlag()` goes on with a request only for `Restore` (`kernel/kernel/task/fair.cpp`). What is left of the request is recorded at every dequeue already (`FairState::request_left`), as service, so it means the same on another CPU.

**Change**
In `Fair::adjust_vlag()`, go on with the request for `Migrated` too. In the comments of `Fair::start_request()` and `FairState::request_left`, say so.

**Reference**
Linux `dequeue_entity()` (`kernel/sched/fair.c`) keeps the deadline relative to the virtual time for every dequeue that is not a sleep, and the feature is named for this case: "Preserve relative virtual deadline on 'migration'" (`PLACE_REL_DEADLINE`, `kernel/sched/features.h`).

**Acceptance**
A ktest under Fair moves a waiting thread to another CPU in the middle of a request and sees as much of it left. `steal.bench` under Fair is no slower. `python3 .agents/skills/verify/scripts/boot_check.py --out out/pi-fair` passes.

## 2. Under Fair, a waiting thread that is made heavier and is not picked at once waits for the end of the running turn

**Severity**
Low: under Fair only, which is not the default discipline, and only when another thread is owed service and has the earlier deadline at that moment.

**Symptom**
In `inversion.bench csv rounds=11` under Fair, three boots, the owner of a contended `Mutex` ran 0.25 ms after it was asked in 52 of 60 rounds of the `elsewhere` cases, and 4.3 to 15.0 ms after in the other eight (`docs/perf/261215/priority-inversion.md`, stage 8).

**Cause**
From reading, not traced in a run. `Fair::profile_changed_preempt()` answers no when the pick is another thread (`kernel/kernel/task/fair.cpp`). The CPU's preemption deadline stays where `Fair::slice_left()` put it when the running thread's turn began, and the weights it was worked out from are gone. The heavier thread may win the pick well before then, and nothing makes the CPU pick again.

**Change**
Decide with the user first. After a no for a thread that got heavier, set the CPU's preemption deadline again from the queue as it is now. That needs a way for `Scheduler::Pi::common()` to do it for another CPU, whose timer only that CPU can program.

**Reference**
Linux has the same limit: `wakeup_preempt_fair()` reschedules only if the task is the pick, and otherwise the next tick looks again, within 1 to 10 ms. A CPU here takes no tick while a thread runs.

**Acceptance**
A ktest under Fair makes a waiting thread heavier while another one has the earlier deadline, and sees it run as soon as it wins the pick, not at the end of the turn. `l resume` of the `elsewhere` cases has no more rows over 1 ms than the pick explains. `python3 .agents/skills/verify/scripts/boot_check.py --out out/pi-fair` passes.

## 3. `Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity` fails on a periodic-tick build

**Severity**
Low: a test that is wrong for `time_oneshot=false`, which is not the default build.

**Symptom**
`ktest sel=Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity` on a `time_oneshot=false` build failed 8 of 10 runs, and 9 of 10 with the hold-off change of `docs/changes/261222/kernel-time.md` taken out: `and the thief that was halted runs them at once`, the thread first seen 6.6 to 11.9 ms after the call where the bound is 8 ms (`REMOTE_WAKE`, `kernel/tests/steal_test.cpp`).

**Cause**
Not established. The figures sit around the 10 ms tick, so the likely one is that the thief in that mode runs what it took only at its next tick. Whether the call should have woken it sooner there is not known.

**Change**
First find out what runs the thread on the thief: the reschedule request's IPI or the tick. If the IPI should and does not, that is a kernel fault; if a periodic CPU cannot, the check skips on a periodic device.

**Reference**
None, this project's own test.

**Acceptance**
The test passes 20 runs in a row on a `time_oneshot=false` build.

## 4. The `FairPick` tests fail in some orders of a shuffled run

**Severity**
Low: a test that does not get the state it needs. Only under Fair and only in a shuffled run (`shuffle=`); in the listed order they pass.

**Symptom**
`ktest sel=all shuffle=2` and `shuffle=3` on a Fair build. In six runs, up to two of the four `FairPick` tests failed in five of them, with a time slice of 64 ms as with one of 8 ms, and none failed with `shuffle=1`. `wrong <= SPOILT_TRIALS_ALLOWED`, 2 to 6 of the 6 trials wrong.

**Cause**
Not traced. The trials that fail take 2.9 s where 0.13 s is usual. That is `wait_for_a_turn()` (`kernel/tests/fair_pick_test.cpp`) giving up after 2000 samples: it waits for a turn whose thread is owed between a third and eleven twentieths of a request, and the two spinners take turns from another start in those runs. A CPU left with a lag by an earlier test is one way to such a start, and two threads that begin at different times are another. Neither was checked.

**Change**
First log the lag at the start of each turn in a run that fails. If the two spinners settle into turns that are never owed that much, the test sets the lag it needs and does not wait for it. If something else runs on that CPU, the test that left it there is at fault.

**Reference**
None, this project's own test.

**Acceptance**
`ktest sel=all shuffle=N` on a Fair build passes for N from 1 to 5, the `FairPick` tests among them.

## 5. A thread whose hard affinity names no online CPU takes the kernel down

**Severity**
Medium: the machine panics. Only kernel code sets affinity today, no system call does.

**Symptom**
On a one-CPU boot, `ipc.bench all suite=extended` pinned a thread to CPU 1 and resumed it: the debug kernel fails `Assertion failed on target_cpu != INVALID_CPU_NUM`, the release kernel page-faults in `Scheduler::unpark_thread()` with interrupts off. The benchmark no longer does this.

**Cause**
`Thread::set_cpu_affinity_hard()` accepts a mask with no online CPU and returns nothing. `Scheduler::select_target_cpu()` then answers `INVALID_CPU_NUM`, which only a debug assertion looks at; `unpark_thread()` uses it as the index into the per-CPU offsets.

**Change**
Not decided. Candidates: refuse such a mask where it is set, which has to say what happens when a CPU goes offline later; or give `select_target_cpu()`'s caller a way to leave the thread blocked. A pin made before the secondaries are up (`task::init()`) has to stay legal.

**Reference**
None, this project's own design.

**Acceptance**
A kernel test pins a thread to a CPU that is not online and resumes it, and the kernel is still running.
