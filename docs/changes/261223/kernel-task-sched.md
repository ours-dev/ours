# kernel-task-sched changes

## An idle thread preempted while it looks for work no longer halts on what it saw before (2026-12-23)

**Files**
- `kernel/kernel/task/idle_thread.cpp` — `IdleThread::run()` keeps preemption off from the look at the queue to the end of the halt, not only across the halt
- `kernel/tests/steal_test.cpp` — `Steal.IdleThreadPreemptedInItsLookLooksAgain`

**Symptom**
`Hotplug.TakesACpuOfflineAndBringsItBackTwice` failed once in 54 runs of the whole suite: a thread moved to an idle CPU, as its own CPU went offline, ran there after 975 ms, where 50 ms are allowed.

**Cause**
The wakeup of the idle CPU was not late. The CPU that was to go offline was: it halted first, with the request pending and the thread still in its queue, and only its lockup heartbeat, up to a second later, woke it.

The idle loop decides to halt from two looks, no transition pending and nothing queued, and holds interrupts off from there to the halt. That keeps an interrupt out. It does not keep a switch out: `steal_work_from()` holds an `AutoPreemptDisabler`, and letting go of one switches if a preemption is pending, whatever the interrupt flag says. So:

| time | CPU 3 |
|---|---|
| -1948 us | the idle thread looks: no request, queue empty |
| -1862 us | a waker has queued a thread; the idle thread is switched away at the end of `steal_work_from()` |
| -11 us | CPU 0 asks CPU 3 to go offline, and sends the interrupt |
| 3 us | CPU 3 takes it, while the thread runs |
| 14 us | `pick_next_thread()` picks the idle thread, as a transition is pending; one thread is still queued |
| 22 us | the idle thread is back where it was, does not look again, and halts |
| 1000018 us | the timer wakes it; it finds the request and goes offline |

Without a transition this does no harm. The idle thread is then picked only once the queue is empty, so what it saw is true again. A pending transition is the one case that brings it back with threads queued, and the interrupt that would end the halt has been taken by then.

**Change**
Before:

```cpp
if (!scheduler.num_runnable() && 0 == scheduler.steal_work_from(Cpu::online_mask())) {
    AutoPreemptDisabler const no_preemption;
    auto const now = start_halt();
```

After:

```cpp
AutoPreemptDisabler const no_preemption;
if (!scheduler.num_runnable() && 0 == scheduler.steal_work_from(Cpu::online_mask())) {
    auto const now = start_halt();
```

A waker that queues a thread in between sends an interrupt, which stays pending while interrupts are off and ends the halt at once.

It comes after the check for a transition, not before it: `go_offline_and_halt()` does not return, and a CPU that comes back enters the loop anew, so a guard held across it would never be let go.

Set aside:

| Option | Why not |
|---|---|
| Look again after `steal_work_from()` | The look and the halt would still be two steps with a switch possible between them; it only makes the window smaller |
| No switch in `enable_preemption()` while interrupts are off | Changes what every `AutoPreemptDisabler` in the kernel does, for one caller |

**Reference**
Linux never preempts its idle task (local checkout at `62cc90241548`): `do_idle()` (`kernel/sched/idle.c`) runs with preemption off, and switches only at its end, in `schedule_idle()` (`kernel/sched/core.c`), whose comment states the rule. Here the guard covers the part that decides and halts, and the loop reschedules with preemption on after it.

**Verification**

Under QEMU with 4 CPUs, how long the moved thread was off the CPU at worst:

| build | test | before | after |
|---|---|---|---|
| Fair | the new test, 4 rounds a run | 917 ms and 926 ms, both runs failed | 337 us and under, 3 runs passed |
| Fair | the move repeated 400 times a boot, in a scratch copy | 45 of 1200 rounds slow, each about 1 s | 0 of 800, 1.3 ms at worst |

- `./ours test` (round-robin, the default): dbg and rel boot, 203 host tests and 175 kernel tests pass, none fails.
- The Fair build, `ktest sel=all`: 197 pass, none fails, 18 are skipped.
- With one CPU the new test is skipped.
- clang-format and clang-tidy report nothing on the changed lines.
- Not measured: a machine whose idle CPUs wait in MWAIT, and real hardware.

**Deliberately not done**
- `IdleThread::come_back()` and `run()` each store Running, and an offline request between the two would be overwritten. Read in the code, not seen in a run.
- The panic "cpu3 had no heartbeat for 10 s" in the same runs is a counting fault of the lockup detector, not this one.

**How it was found**
The saved log of the failing run said that CPU 3 went offline 975 ms after its last worker had stopped, so the time was lost before the move and not after it. A per-CPU ring in memory then recorded interrupts, switches, looks and halts without printing, over a test that only repeats the move: 45 of 1200 rounds were slow, each by about a second.

The test took three tries. Its first two hardly ever failed without the change, and the ring said why: another CPU took the thread before the request came, so the queue was empty and the halt was right. With stealing off from there on, every round hits.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Interrupts are off from the look to the halt. Why is that not enough to keep the look true?
2. Why does the same switch do no harm when no transition is pending?
3. A waker queues a thread while preemption is off here. What ends the halt?

## A request to go offline that comes as a CPU comes back is no longer overwritten (2026-12-23)

**Files**
- `kernel/kernel/task/idle_thread.cpp`, `kernel/include/ours/task/idle_thread.hpp` — the idle loop is a function of its own, `IdleThread::loop()`. `run()`, the boot's way in, stores Running first; `come_back()` calls the loop directly
- `kernel/tests/hotplug_test.cpp` — `Hotplug.ARequestAsTheCpuComesBackIsAnswered`

**Symptom**
Found by reading, then reproduced. `take_cpu_offline()` never returns, whatever its deadline, and holds the hotplug lock: from then on no CPU goes offline or comes back. It takes a thread queued on the CPU before its idle thread is back in the loop, and a request to go offline while that thread runs. No ordinary run has shown it, about 2000 offline and online rounds among them.

**Cause**
A CPU that came back stored {Running, Running} twice: in `come_back()`, before the signal that it is online, and in `run()`, whose store is for the boot, where the state is still {Booting, Running}.

After the signal, the CPU may be asked to go offline. The second store wrote over whatever was asked by then. The gap looks like a few instructions and is as long as other threads keep the CPU, since interrupts go on in it:

| time | event |
|---|---|
| 0 | CPU 3, `come_back()`: stores Running, signals, turns interrupts on |
| 0.17 ms | a thread already queued runs; the idle thread is still in `come_back()` |
| 3.22 ms | CPU 2, `transition()`: stores {Running, Offline} |
| 3.27 ms | the request brings the idle thread back, and it enters `run()` |
| 3.30 ms | `run()` stores {Running, Running}: the request is gone |
| 1002 ms | the deadline passes; `transition()` finds another state than it asked for |

The last step makes a lost request a hang. `transition()` withdraws with a compare-and-swap from the state it asked for. If that fails, it takes the CPU to have claimed the request, and waits for it with no deadline. That is right only if nothing but a claim ever replaces a request, and the store in `run()` did.

**Change**
Before:

```cpp
arch::local_irq_enable();
run();    // stores {Running, Running}, then loops
```

After:

```cpp
arch::local_irq_enable();
loop();   // writes the state only once claim() has succeeded
```

Set aside:

| Option | Why not |
|---|---|
| `come_back()` leaves the store and the signal to `run()` | A thread pinned to the CPU that never sleeps would keep the idle thread from ever saying that the CPU is back |
| A compare-and-swap from Booting in `run()` | Hides the second store instead of removing it |
| A deadline on the last wait in `transition()` | The caller would go on with a CPU in an unknown state; the request would still be lost |

**Reference**
None, this project's own state machine. The rule it now keeps: a request is replaced only by the CPU that claims it, or by the caller that withdraws it, each with a compare-and-swap.

**Verification**

Under QEMU with 4 CPUs:

| build | the new test before | after |
|---|---|---|
| Fair | fails in its first round, no answer in 5 s to a request with a deadline of 1 s | 4 runs of 3 rounds pass, about 0.1 s a run |
| round-robin | the same | the same |

- `./ours test` (round-robin, the default): dbg and rel boot, 203 host tests and 177 kernel tests pass, none fails.
- The Fair build, `ktest sel=all`: 199 pass, none fails, 18 are skipped.
- `Hotplug.*` with 1, 2 and 3 CPUs: none fails. The new test needs 3 and is skipped below that.
- clang-format and clang-tidy report nothing on the changed lines.
- Not measured: real hardware.

**Deliberately not done**
`transition()` keeps its unbounded last wait. A claimed transition is the CPU's own work with interrupts off, and there is nothing to go back to.

**How it was found**
Reading `come_back()` while looking for the cause of the entry above. The reproduction queues a thread the moment the CPU is in the active mask, and hit in its first round. A trace of every write to the state then showed `run()` replacing {Running, Offline}.

**The user's prediction**
None

**Three questions you should be able to answer**
1. The two stores write the same value. Why is the second one not harmless?
2. What can run between `local_irq_enable()` and the next line, and for how long?
3. Why does a request that is lost hang its caller, although the caller gave a deadline?

## The FairPick tests judge the kernel and not when the timer goes off, and no longer fail in a shuffled run (2026-12-23)

**Files**
- `kernel/tests/fair_pick_test.cpp` — the moment the timer is set for and the switch after it went off are judged apart; each trial has spinners of its own; the timer is read once the CPU has picked for the wakeup; a trial that did not start as it has to is run again
- `kernel/tests/timer_queue_test_access.hpp`, `kernel/include/ours/time/timer_queue.hpp` — the tests' one door into the timer queue, for a CPU's preemption deadline
- `kernel/tests/BUILD.gn` — the new header

**Symptom**
On a Fair build `ktest sel=all shuffle=2`, `shuffle=3` and `shuffle=4` failed in `FairPick.AThreadThatWaitsRunsOnceTheRunningOneOwes`, 2 to 6 of its 6 trials wrong. In the listed order it passed. At times a trial of `FairPick.AYieldGivesTheCpuUp` took 2.9 s where 0.13 s is usual.

**Cause**
The tests were wrong, not the kernel. There were three causes.

1. The timer interrupt came late. The test wants the new thread to run within 4 ms of the moment the running one owes. Each step was recorded. The timer was set for the right moment, and the CPU switched within 0.1 ms of the interrupt, but the interrupt itself came 4 to 6 ms after the moment it was set for. The order of the tests matters because of the HPET. Once a CPU has its local timer, `HpetChannel::shutdown()` masks the HPET's interrupt, and the comparator stays periodic and goes on matching every 10 ms in the emulator. `TickReplace` and `TickBroadcast` switch it to one-shot, and that ends. A kernel that switches it to one-shot at boot is late from the start, with no other test run:

| kernel, only this test, 14 runs | switch after the moment set, median / max | failed |
|---|---|---|
| as it is | 1.6 / 2.8 ms | 0 |
| HPET made one-shot at boot | 5.4 / 6.2 ms | 14 |

The likely reason is that the host puts off the timers of a process that seldom wakes up. That was not traced, and it does not always happen: some hours later the second kernel was at most 2.9 ms late. A busy host does the same to any kernel. With a load of 20 the first one failed 9 of 14 runs, up to 41 ms late.

2. The start a trial needs went away. A trial begins with a turn whose thread is owed between a third and eleven twentieths of a request. Two spinners take turns, and what each is owed as its turn begins follows from how far apart their requests started. A yield starts a request anew, so in `AYieldGivesTheCpuUp` that distance moved by about 2.4 ms per trial. The time until the running thread owes fell from 47.8 ms in the first trial to 35.6 ms in the sixth, and the limit is about 32 ms. Past it no turn ever qualified, and `wait_for_a_turn()` gave up after its 2000 samples.

3. A machine that stands still spoils a trial, and a busy host makes that happen often. This was seen only once the first two were mended, with three machines at a time. What the running thread is owed counts from its last charge, and the test counted from the wakeup. In one trial 12.4 ms passed between the two, and the timer looked 12.4 ms late. In two others the spinners had started so far apart that the running thread owed only as its request ended. The timer is then set for the end of the request, which is right, and the trial cannot tell the two apart.

**Change**
What the kernel does is judged in two parts, with the interrupt's own delay between them left out:

```cpp
// before
return trial.kept && trial.until_it_owes + AT_ONCE < trial.until_request_ends &&
       trial.waited + AT_ONCE > trial.until_it_owes &&
       trial.waited < trial.until_it_owes + AT_ONCE && trial.picks <= MAX_PICKS;
// after
if (trial.kept && !trial.owes_well_before_the_end()) {
    return Verdict::Unfit;
}
return right_if(trial.kept && trial.is_timer_set_for_it() && trial.since_timer &&
                *trial.since_timer < AT_ONCE && trial.picks <= MAX_PICKS);
```

`is_timer_set_for_it()` compares the deadline in the CPU's timer queue with the arithmetic. The charge the arithmetic counts from is somewhere between the wakeup and the test's look at the running thread, so any moment in between will do. That window is 2 ms wide unless the machine stands still. `since_timer` runs from the moment the count of passed deadlines went up (`TimerQueue::num_preemption_deadlines_passed()`) to the new thread's first run.

A trial that is `Unfit` is neither right nor wrong, and another is run in its place, up to 12 for the 6 that are judged. Too few fit ones fail the test.

`run_trials()` starts new spinners for each trial, so the distance between their requests is the same each time. It also ends them when a trial's new thread could not be made, where it left them running before.

| option | why not |
|---|---|
| Allow more than 4 ms | A busy host was 41 ms late, and the rest of the request, which the test has to tell apart, is only 14 ms |
| Stop the HPET at boot | The test would then fail each time and not in some orders. The delay is the machine's either way |
| Allow more spoilt trials than one | A trial with a wrong start would still count against the kernel |
| Pull the two spinners apart before each trial | It takes a hand in the scheduler's state, where two new threads get there by themselves |

**Reference**
None, this project's own test.

**Verification**
- A timer made 6 ms late on purpose, on CPU 1 alone: the old test fails 8 of 8, the new one passes 8 of 8. The new thread ran 7.4 ms after the moment set (median, 8.9 at most) and 0.06 ms after the timer went off (0.17 at most).
- Three faults put in on purpose. The timer set for the end of the request: fails 8 of 8. The switch held back for 8 ms after the interrupt: 8 of 8. No switch at all: 2 of 2.
- The kernel as it is: all four tests 8 of 8. The timer was set within 0.16 ms of the arithmetic in all 48 trials.
- A busy host, four machines at a time and a load of 17 to 20 on 15 CPUs: `AThreadThatWaitsRunsOnceTheRunningOneOwes` failed 1 of 80 runs. Without the mend of the third cause it was 4 of 80 beside them. In the one that is left CPU 1 stood still for 5 and for 12 ms between the interrupt and the switch, in two trials of six.
- `ktest sel=all shuffle=N` on a Fair build, N from 2 to 4, the three orders that used to fail, at the same time: the four tests passed in all three. `Preempt.SlicesEndAtTheDeadline` failed in 3. The commit that turned it on again (`7e4f4b090`) calls it not stable yet, and it has also failed in a run before any `FairPick` test. In an earlier round, with a load of 23, `FairDebt.AnOwnerThatOwesRunsAtOnce` and `FairRequest.AThreadThatOwesALittleWaitsThatLongOnly` failed once each.
- `./ours test`, both images, together with the two entries above. Fair: host tests 203 passed, `ktest` 199 passed, 18 skipped. Round-robin: 203 passed, `ktest` 177 passed, 40 skipped, the `FairPick` tests among them. `clang-tidy` reports nothing on the changed files.
- Not measured: hardware.

**Deliberately not done**
- The HPET stays masked and periodic once the local timers have taken over. It raises no interrupt, and only an emulator has work from it.
- How late the interrupt comes is not judged here. `Preempt.SlicesEndAtTheDeadline` has a bound for that.

**How it was found**
A trial that failed was recorded in full: when the timer was due, when it fired, when the CPU switched. That put the whole delay before the interrupt. Then one machine ran the groups of tests one after another with a probe of sleeps between them. The delay changed after `TickReplace` and after `TickBroadcast`, and stayed. Both end by stopping the HPET, so a kernel that stops it at boot was the check.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why can stopping a device that raises no interrupt make another timer late?
2. Why does the test need both the moment the timer is set for and the time since it went off?
3. Why did a yield in one trial spoil the start of the next one?

## The Preempt test judges what the timer is set for and who is picked, not how long a turn lasts (2026-12-23)

**Files**
- `kernel/tests/preempt_test.cpp` — the spinners look at their CPU with interrupts off; the bounds on the longest turn and on the probe timer's lateness are gone
- `kernel/tests/scheduler_test_access.hpp` — how many times a CPU has switched threads
- `kernel/tests/BUILD.gn` — the two headers of test access
- `docs/repairs/261107/preempt-bounds.md` — deleted, its one item is this one

**Symptom**
`Preempt.SlicesEndAtTheDeadline` failed now and then, on a Fair build more often: the longest turn was 15.06 ms, 14.22 ms or 21.76 ms where 14 ms are allowed, a slice of 8 ms and 6 ms for lateness.

**Cause**
The test was wrong, not the kernel. A turn ends once the timer interrupt has come, and two things make that later than the bound allowed for.

1. The interrupt is late, by as much as the machine likes. The host puts off the timers of an emulated CPU: by about 2 ms for a wait of 8 ms on this one, and by tens of milliseconds, 92 at most, if the emulator runs in the host's power-saving class. With four machines at once, in the host's lower latency tiers, it was 78 ms at most.
2. Under Fair a turn is late twice. What one spinner ran too long is given back to the other, whose turn is longer by that, and ends late itself. The bound had room for one lateness.

One failing turn, recorded in the timer queue:

| turn | length | made of |
|---|---|---|
| B | 11.9 ms | set for 8.0, 3.9 late |
| A | 15.0 ms | set for 1.35, 1.2 late; B still owes, so set for 7.5, 5.0 late |

The kernel's own part was right in every run, the failing ones too: no deadline was set more than 8.00 ms ahead, and the CPU picked again 0.03 ms after the interrupt in the median, 1.3 ms at most.

**Change**
Each spinner looks around all the while it runs. A look is done with interrupts off, so what it reads belongs to one moment, and these hold at every one of them, however late an interrupt is:

| before | after |
|---|---|
| no turn is longer than 14 ms | the CPU's deadline is set, at most a slice ahead, and the device is armed for it or for something earlier |
| | after its slice a spinner goes on only while the one that waits owes service; under round-robin nobody does |
| most turns last 7 to 14 ms | most turns last at least 7 ms |
| the probe timer fires within 4 ms | as the probe timer is armed the device is armed for it, and it fires |

The checks on the other CPUs and on the hand-off are as they were. The spinners' state is leaked if one of them does not end, where it was freed under it before.

Set aside:

| Option | Why not |
|---|---|
| Wider bounds | Two latenesses of 5 ms are more than a slice, so a turn that missed its end would pass as a late one |
| A slice of 64 ms for the spinners | A machine that stands still for tens of milliseconds would still fail it |
| Some interrupts have to be on time, one in four within 4 ms | Tried. In the host's power-saving class it failed 19 of 20 runs |

How late a timer fires is left to `Timer.ForwardLatenessHoldOffAndRestartCancel`, which allows a median of 2 ms.

**Reference**
None, this project's own test.

**Verification**
Under QEMU with 4 CPUs, the new and the old test in turn in the same boot. Runs that failed:

| machine | discipline | new | old |
|---|---|---|---|
| as it is | Fair | 0 of 12 | 0 of 12 |
| as it is | round-robin | 0 of 12 | 0 of 12 |
| each timer late by a quarter of its wait more, on purpose | Fair | 0 of 12 | 2 of 12 |
| the emulator in the host's power-saving class | Fair | 0 of 10 | 10 of 10 |
| the same | round-robin | 0 of 10 | 10 of 10 |
| six machines at once | Fair | 0 of 28 | 3 of 28 |
| the same | round-robin | 0 of 28 | 2 of 28 |

Kernels with a fault put in on purpose, four runs each:

| fault | new failed | old failed |
|---|---|---|
| the deadline set for two slices | 4 | 4 |
| the deadline set for half a slice | 4 | 4 |
| no reschedule once the deadline has passed | 4 | 4 |
| the device not armed for the deadline | 4 | 4 |
| the device not armed for a timer due sooner | 4 | 3 |
| the running thread picked again one time in four, Fair | 4 | 0 |
| the same, round-robin | 4 | 4 |
| an idle CPU given a slice | 4 | 4 |
| the device set 6 ms late | 0 | 4 |

The last one is the Timer test's: it failed 3 of 3 on that kernel, and passed 3 of 3 without the fault.

- `ktest sel=all shuffle=N` on a Fair build, N from 2 to 4, at the same time: 199 passed, none failed, in all three. The old test had failed in 3.
- `./ours test`, both images, on top of the chain lock transactions. Fair: host tests 204 passed, `ktest` 207 passed, 18 skipped. Round-robin: 204 passed, `ktest` 185 passed, 40 skipped. The figures above are from before them. `clang-tidy` reports nothing on the changed files. One Fair run before that, with another build on the machine and a load of 33, failed `FairProfile.AWaitingThreadMadeHeavierRunsAtOnce`: the reschedule was sent, and the CPU had not switched 4 ms later. This change does not touch that test, and its failure was not looked into further.
- Not measured: hardware. The failures on record had a timer about twice as late as this host's usual, and that state did not come back by itself. The kernel whose timers are late by a quarter more gave the same figures: 84 to 86 turns, the longest 12.6 to 15.0 ms.

**Deliberately not done**
No bound on how long a turn may last at most. A machine that stands still makes it as long as it likes, and what the kernel can do about it is checked at every look.

**How it was found**
A ring in memory recorded when each deadline was set, for when, and when it was found passed, without printing. The same kernel was then run in the host's normal and in its power-saving class: only the interrupt's lateness differed.

A first form of the new test failed once in 126 runs, under round-robin on a busy host. The other spinner had been switched in, stood still for its whole slice and was switched out again before it had looked, so the first one seemed to have gone on. The CPU's count of switches tells the two apart; beside the final form the first one failed once more, in 28 runs.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why is a turn late twice under Fair, and only once under round-robin?
2. Why must a look read the deadline, the device and the counts with interrupts off?
3. A spinner's slice is over and it runs on. What tells a fault from a CPU that is right?

## The FairProfile and FairDebt tests count the CPU time a thread had, not the time that passed (2026-12-23)

**Files**
- `kernel/tests/turn_log.hpp` — new: `TurnLog`, the turns two spinners take on a CPU, written down by the spinners, and what the running one did about a request to give way
- `kernel/tests/fair_profile_test.cpp`, `kernel/tests/fair_debt_test.cpp` — judge by it; a trial the machine spoilt is run again, and none may go wrong
- `kernel/tests/BUILD.gn` — the new header

**Symptom**
On a busy host tests of the two groups failed now and then on a Fair build, `FairProfile.AWaitingThreadMadeHeavierRunsAtOnce` and `FairDebt.AnOwnerThatOwesRunsAtOnce` among them: a CPU that was asked to give way had not switched 4 ms later. With the emulator in the host's power-saving class seven of the ten did.

**Cause**
The tests were wrong, not the kernel. They asked from CPU 0, slept for 4 ms, and looked whether CPU 1 had switched. The clock went on where a CPU did not:

1. CPU 1 stood still. In the trials that failed it was away for 16 ms in the median and 76 ms at most, and switched 0.06 ms after it had taken the interrupt.
2. CPU 0 stood still, or its timer came late. A sleep of 4 ms can take 90 ms in the power-saving class. By then the debt that was to be read had been paid, and the turn that was to be watched was over.

One spoilt trial was allowed for in four. A busy host spoils more, and a fault that shows in one trial of four would have passed.

**Change**

| | before | after |
|---|---|---|
| who watches CPU 1 | CPU 0, from time to time | the threads on CPU 1, all the while they run |
| "within 4 ms" | the clock | CPU time the running thread had; a gap of more than 0.2 ms between two looks is not counted |
| a switch at the end of the slice | an answer to the request | no answer: the trial cannot be told |
| the start a trial needs | taken for granted once the turn has begun | checked for the moment the request was made |
| trials that may go wrong | 1 of 4 | none; one that is not fit to be judged is run again, 32 times at most |

`TurnLog::response()` tells three answers apart: the thread gave way with less than the limit used, it went on for as much as the limit, or neither can be said.

What a thread is owed is read as of its last charge, which is the switch, and the first look comes later if the CPU stands still in between. So a bound is used where the exact figure cannot be had: a turn's debt counts from the last look of the turn before, what an owner owes as it comes to run is what it owed when asked less all the time since, and what it owes after its release has the time until the other thread's first look added.

```cpp
// before
sleep_for(AT_ONCE);
auto const after = SchedulerTestAccess::running(WORKERS_CPU);
outcome.has_switched = after.switches != before.switches;
// after
auto const response = turns.response(before, after, AT_ONCE);   // GaveWay, WentOn or Unclear
```

Set aside:

| Option | Why not |
|---|---|
| A longer limit | A CPU was away for 76 ms, longer than the slice of 64 ms, after which it switches anyway |
| More spoilt trials allowed | A kernel that is wrong now and then would pass |
| Only the count of reschedules sent | A reschedule that is sent and never arrives, or 10 ms late, would pass |

**Reference**
None, this project's own test.

**Verification**
Under QEMU with 4 CPUs, the new and the old tests in turn in the same boot. Runs of a test that failed, all ten tests together:

| machine | new | old |
|---|---|---|
| five machines at once | 0 of 100 | 0 of 100 |
| the same, the emulators in the host's power-saving class | 0 of 100 | 58 of 100 |

- With 40 threads of the host's utility class beside five machines, a load of 60: of 240 runs of the new tests on four of them 1 failed, because only 1 of its 32 trials was fit to be judged. No trial that was judged went wrong. On the fifth, new and old in turn: 0 of 20 and 9 of 20.
- Kernels with a fault put in on purpose, one run each. "Told" is by the tests that are about it:

| fault | told by the new tests | by the old |
|---|---|---|
| the reschedule is counted and not sent | 4 | 4 |
| it is sent 10 ms late | 4 | 2 |
| a change of weight never asks for a pick | 4 | 4 |
| it always does | 4 | 3 |
| the waiter waits for its owner's debt | 3 | 3 |
| the debt is forgotten at the release | 2 | 2 |
| the debt set aside is not asked for | 1 | 1 |

- `./ours test`, both images. Fair: host tests 206 passed, `ktest` 208 passed, 18 skipped. Round-robin: 206 passed, `ktest` 186 passed, 40 skipped, these two groups among them. `clang-tidy` reports nothing on the changed files.
- Not measured: hardware.

**Deliberately not done**
- On a host busy enough, a run can end with too few trials fit to be judged, and fails. It says how many there were. Passing it would hide a kernel that never answers.
- With the reschedule 10 ms late, the four tests say that too few trials could be told, not that the CPU was late: that fault holds up the CPU that asks as well.

**How it was found**
A ring in memory recorded when the reschedule was sent, taken and acted on. The whole delay was before the interrupt was taken.

The new tests were then run on a host with a load of 60 to 180, and each trial that went wrong was looked into and not allowed for. Every one was the test's: the change made so late in the turn that the thread it was about was owed nothing any more; a waiter seen asleep before its weight had reached the owner; an owner that let go before anybody waited; a turn whose thread was put off the CPU before it had looked, so that the thread before it seemed to go on. The last one is told by the CPU's count of switches.

**The user's prediction**
None: the user has paused predictions.

**Three questions you should be able to answer**
1. Why is a turn that ends with its slice no answer to a request to give way?
2. What a thread is owed is read as of its last charge. Which way is the figure wrong if the CPU stands still before the thread's first look?
3. Why is a trial that cannot be told run again, and one that went wrong not?

## A busy CPU takes a thread when the two differ by two (2026-12-23)

**Files**
- `sched_domain.hpp` — `PullBudget` takes the gap between the two loads; the first thread of a busy CPU may fill half of it
- `balancer.cpp` — `steal_work()` hands the gap to the budget
- `sched_domain_test.cpp`, `balancer_test.cpp`, `steal_test.cpp`

**Symptom**
With four busy CPUs holding 3, 1, 1 and 1 threads nothing moved. `Balancer.ABusyCpuTakesFromABusierOne` failed on eight CPUs and passed on four.

**Cause**
`pull_amount()` and `PullBudget` were made for an idle CPU, whose first thread is taken whatever it weighs. A busy one takes only what fits in what it is short of the mean, and a shortfall under one thread fits none. The mean also counts CPUs that may not run the waiting threads, so affinity left splits as wide as 5 and 1.

**Change**
Before, every thread of a busy CPU: `if (m_left < load) return false;`. After, the first may also be taken when `load <= gap - load`, that is, when the victim still holds at least as much as the taker after the move. Such a move lessens the sum of the squares of the two loads, so no thread goes to and fro. Not chosen: comparing the two CPUs alone, which would drop the mean that sizes a batch.

**Reference**
Linux `calculate_imbalance()`, as for `pull_amount()`; body not read for this change.

**Verification**
The new `Balancer.BusyCpusEvenOutADifferenceOfTwoThreads` failed on four CPUs before the change. After it, `./ours test` on both disciplines has no failure: ktest 224 passed (Fair) and 201 (round-robin), host 206. `ktest sel=all` passes on one and eight CPUs, and five rounds each of the scheduler tests on eight and of the balance and steal tests on four have no failure, on both. A host test evens every split of up to twelve threads over four busy CPUs to within one. clang-tidy: nothing on the changed lines.

**Deliberately not done**
The `Steal` round with a busy thief asserted that it takes none with more than two CPUs in view; it now asserts that it ends with exactly one. A look made from a preemption counts the thread whose wake caused it: repair item 39. The acceptance of item 22 named `hotplug.test`, which no longer exists; it was checked with a test that was not kept.

**How it was found**
The check after a hotplug first failed under round-robin. Printing each CPU's load over a second showed the CPU that came back looking every 32 ms and taking nothing, with a load of two threads whenever it could be read: the second was the polling test thread.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why can a move that leaves the victim no lighter than the taker not be undone by the next look?
2. Why does the gap rule apply to the first thread only?
3. Why did a test thread that sleeps most of the time change what every look on its CPU saw?

## The baseline's scheduler fixes meet `Placement` (2026-12-23)

**Files**
- `scheduler.cpp` — `yield_to_thread()`, `migrate_thread()`
- `scheduler.hpp`, `scheduler_state.hpp`, `scheduler_pi.cpp` — the branch's side of the conflicts
- `sched_stress.cpp` — counts steals through `Balancer`

**Symptom**
The baseline fixed a wake onto an offline CPU, a priority change racing a move, and `yield_to()` of a thread of another CPU, on the code this branch had restructured.

**Cause**
The two were made side by side.

**Change**
The first two need nothing here: `with_target_rq()` places by the rule of the baseline's `accepts()`, and `Placement` is one value, so no read of where a thread is can fall between two writes. So `accepts()`, `place_woken()` and `is_settled_on()` are not taken. The yield is ported: it asks `Placement` under this run queue lock and takes no PI lock, where the baseline tries the thread's, as where a thread is and whether it is queued were two fields there. A nomination is now cleared in `dequeue_thread()`, as the baseline does, so `migrate_thread()` no longer clears it itself.

**Reference**
The baseline's records in `docs/changes/261223/kernel-task.md`.

**Verification**
In the merge commit.

**Deliberately not done**
None.

**How it was found**
Merging the baseline.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why can a thread read as queued on this CPU not leave while this run queue lock is held?
2. Why does one atomic value make the order of the two reads stop mattering?
3. Why does a dequeue with Save keep the nomination?
