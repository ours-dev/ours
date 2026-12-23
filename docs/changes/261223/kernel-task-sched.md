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
