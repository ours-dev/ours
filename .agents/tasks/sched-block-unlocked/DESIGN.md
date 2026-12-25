# sched-block-unlocked: a thread that blocks lets go of its PI lock before it enters the scheduler

**Date**: 2026-12-24
**Status**: Accepted; all four steps done (2026-12-25)

## Problem
A thread that blocks takes its own PI lock to decide (look for a signal, write its state, join a wait queue) and keeps it into `reschedule_common()`. `switch_context()` therefore has a flag for it, `holds_pi_lock`, lets the lock go before the switch, and takes it back afterwards for the caller's guard to release. The lock belongs to the caller's chain lock transaction, so that crosses the switch as well: `set_aside()`, `put_back()`, `restart()`, `acquire_first_in_chain()`, `finalize()`.

Since `on_cpu` came in (`.agents/tasks/sched-core/DESIGN.md`, S5) it protected one thing, `Pi::common()` telling from a thread's state that it is on no run queue, and since step 1 nothing. `unpark_thread()` waits in `wait_until_off_cpu()` before it writes the thread's state, so a waker that gets the PI lock early stops there. `exit()` shows it: it writes Dead, lets go of the lock, queues a Dpc, and takes the lock again only because the scheduler asks for it.

## Goals and non-goals
- No PI lock, and no chain lock transaction, enters the scheduler or crosses a switch.
- A kill, a timeout or a wake that comes at any moment of a block is not lost.
- Not: deciding to block without a lock, as Linux does.
- Not: waking a thread in place while it is still on its way out (see Alternatives).

## Design

```text
the thread, on CPU A                         a waker, on CPU B
  interrupts and preemption off
  PI lock
    signals looked at, state = Parked,
    on the wait queue
  PI unlock                                  PI lock: sees Parked
  run queue lock: leaves the queue           wait while on_cpu
  unlock, switch
  [the next thread] on_cpu = 0               state = Ready, on a run queue
                                             PI unlock
```

The counterpart is Linux: `__schedule()` takes the run queue lock alone and reads `prev->__state` under it, and `try_to_wake_up()` takes `p->pi_lock` and waits for `p->on_cpu`. Zircon keeps the thread's lock across the switch and hands it over.

### Invariants
What the PI lock gave across the switch was one sentence: *whoever holds T's PI lock and sees T asleep knows that T has left its run queue.* It goes. These stay, and are enough without it:

| | Invariant | Kept by |
|---|---|---|
| I1 | A CPU is on T's stack only while `on_cpu` is set | the CPU that picks T sets it under its run queue lock; the same CPU clears it, off the stack |
| I2 | T goes to sleep by its own write, under its PI lock. It is made Ready by another's, under that lock and with `on_cpu` clear | `unpark_thread()`, which waits before it writes |
| I3 | Whoever holds T's PI lock sees all that T writes to go to sleep or none of it: state, wait queue, `interruptible`, status. An interruptible sleep does not begin with a kill pending | one section under T's PI lock, which looks at the signals first |
| I4 | A run queue's total is the weight of the threads on it, and only its lock tells which they are. T's state does not | every change of a weight or of the queue, under that lock |
| I5 | From T's PI unlock until `on_cpu` clears, its CPU waits for nobody who may be waiting for that | interrupts and preemption off, and leaf locks only |

I4 was broken by an exit until step 1 (below). I5 is new: with the lock held to the switch it held by itself.

In place of the old sentence: *asleep, and `on_cpu` clear, means off every run queue*, while no dequeue is delayed.

### Contracts
**To block**: `Scheduler::park_thread()`, called by T for itself. `reschedule()` is for a thread that stays runnable.

| | Now | After |
|---|---|---|
| Before | T is current here, and not Running | the same |
| | interrupts and preemption off | the same, **since before the PI unlock** |
| | T's PI lock held | **not held, and no transaction active** |
| | | all of I3 written before the unlock |
| | | since the unlock, only leaf locks taken: this CPU's timer queue's |
| After | T is Running, perhaps on another CPU; interrupts and preemption off | the same |
| | woken once, and the status is that waker's | the same |
| | T's PI lock held again | **nothing held; whatever the lock guards is to be read again under it** |

An exit has the same first half and does not return. It may queue its Dpc after the unlock, because nobody wakes a Dead thread, so nobody waits for its `on_cpu` with a lock held.

**To wake**: `unpark_thread(T)`. Unchanged, and what the block now relies on.
- Before: T's PI lock is held, T is asleep and in no wait queue, and the caller holds no run queue lock and no timer queue lock. It is not on the CPU that T is leaving, which I5 sees to.
- After: T is Ready and on one run queue. The PI lock is still held.

**To change what a sleeper is ordered by**: `Pi::common(T)`, an affinity.
- Before: T's PI lock is held, and its wait queue's if it is in one. That T is asleep says nothing of its run queue.
- After: I4 holds. T's state is not written, and `on_cpu` is not waited for.

`reschedule_common()` asserts the conditions before a block that it can see: interrupts and preemption off, no PI lock of T's held, no active transaction.

### Interfaces
```cpp
/// Runs |attempt| until it does not back off, and then, unless it answered a status, waits. Nothing
/// is held while waiting, and interrupts are off from the attempt's unlock to the switch.
template <typename Attempt>  // -> Transaction::Result<ustl::Option<Status>>
static auto WaitQueueBase::park(Thread *curr, time::Deadline deadline, Attempt &&attempt) -> Status;
```

`until_done()` restores the interrupts as it returns, which is too early here. It gets a second form that takes the caller's `StateSaver`, so that they come back on while it backs off and stay off after it.

`WaitQueueBase::park()` keeps I5 for every wait queue. `sleep_etc()`, `do_suspend()` and `exit()` keep it each for itself.

| Site | Change |
|---|---|
| `WaitQueueBase::park_thread()`, `Event`, `Semaphore`, `RwLock` (two), `OwnedWaitQueue::park_and_assign_owner()` (two) | the attempt ends once the thread is queued; `park()` does the rest |
| `Mutex::take_or_park()` | the same, and what it does after a wake moves behind `park()`. The largest change |
| `sleep_etc()` | the guard ends before the call. `WaiterState::sleep()` writes status and `interruptible` and parks in one: the writes move under the lock, for I3 |
| `do_suspend()` | the guard ends before the call; it looks for a kill afterwards under a guard of its own |
| `exit()` | the second guard goes |
| `park_thread_postamble()` | runs with no lock. Its write of `m_interruptible` goes: the flag is read only of a thread that is Parked or Sleeping, and every sleep writes it. (A wake need not: `unpark_thread()` with a list, for `Event`, `Semaphore` and `RwLock`, leaves it.) |
| `switch_context()` | loses `holds_pi_lock` and all that follows from it; asserts that no transaction is active |
| `ChainLockTransaction` | loses `set_aside()` and `put_back()` |

### States and operations
As another CPU finds a thread whose PI lock it holds. The second row is new for a park, a sleep and a suspend, and is what `exit()` shows today.

| Thread \ operation | wake, timeout, kill, resume | weight change | new affinity | steal | pick | reap |
|---|---|---|---|---|---|---|
| Running or Ready | cannot wake; a kill interrupts it | requeued under the run queue lock | moved, or asked to leave | if Ready and not `on_cpu` | as usual | cannot |
| asleep, still on its run queue and CPU | waits for `on_cpu` | requeued, as a running thread. Wrong before step 1 | the masks only; the wake reads them | skipped: not Ready | its own CPU's only: the block itself | waits: `exited()` comes after the switch |
| asleep, off the queue, `on_cpu` | waits for `on_cpu` | written | the masks only | cannot: in no queue | cannot | waits |
| asleep, off its CPU | onto a run queue | written | the masks only | cannot | cannot | frees it if Dead |
| asleep, its dequeue delayed (`sched_delay_dequeue`, off by default) | no wake in place exists: open | requeued. Wrong before step 1 | the masks only | skipped: not Ready | must finish the dequeue; **runs it today** | must not come up: an exit must not be delayed; **it can be today** |

### The one place that has to change with it
`Scheduler::Pi::common()` took a parked thread to be on no run queue and wrote its weight without the run queue lock. Between the unlock and the dequeue that is false. A Mutex shows it:

```text
T holds Mutex M, weight 1, and blocks on N: state = Parked, PI unlock
W parks on M: T inherits 2, weight 3, written with T still counted on its CPU as 1
T leaves its run queue: the total loses 3 where it had gained 1, for good
```

It asks the run queue, as Linux does with `task_on_rq_queued()`: under the run queue lock, `runqueue_state().is_active()` says whether to take the thread out, write, and put it back. This makes one case of the three it had. `evaluate_preempt()` is asked for a runnable thread only.

The fault existed already for a thread in `exit()`, which is Dead with its lock free before it leaves the queue (`dying` in the model): a test that changes the weight of an exiting thread found the total wrong after the first exit. Nothing outside the tests changes the weight of such a thread.

### Waiting for `on_cpu`
From the unlock to the clear the blocking CPU takes two locks: its timer queue's, to arm the timeout and again for the next thread's deadline, and its run queue's, which it holds that second time. No holder of them waits for this thread's `on_cpu`. A timer's handler runs with the timer queue unlocked, and `enforce_affinity()`, which does wait with a run queue lock held, first returns for a thread that is not runnable. A waker does not wait longer than now: it spends the same time spinning on the PI lock.

### Steps
1. `Pi::common()` asks the run queue. Right by itself, and fixes `exit()`. **Done 2026-12-24**, `docs/changes/261224/kernel-task-sched.md`.
2. `until_done_under()`, which runs a transaction under state the caller keeps, and `park()`. The scheduler accepts a block with no PI lock and no transaction, and `switch_context()` asks the lock (`is_held()`, which answers for this CPU) in place of the flag: without that `park()` could not be run, so it moved here from step 3. **Done 2026-12-24**.
3. The sites, one commit each. **Done 2026-12-25**: no wait keeps a PI lock. `park_thread_postamble()` went: only tests park keeping theirs now, through `park_queued()`, until step 4.
4. `switch_context()`, `set_aside()`, `put_back()` and the assertions. **Done 2026-12-25**.

The four comments that leant on the lock being held to the switch are rewritten. No thread cancels its timer holding its PI lock now, so the two timer handlers could simply take it. They still only try it (`trylock_or_cancel()`): a woken thread spins in `cancel()` until the handler returns, and the try lets the handler give up rather than wait for whoever holds that thread's lock. The user decided on 2026-12-25 to keep it so.

With step 4, "a block holds its PI lock from the reason to the switch" and the entry on `set_aside()` in `kernel-design` (`references/task.md`, both of 2026-12-23), and "The park happens inside the attempt" and "Across a context switch" in `docs/design/261222/chain-lock-transaction.md`, are rewritten.

## Alternatives considered
- **As it is.** Right, and costs a second acquisition of the PI lock for every block, which the thread can meet its own waker in.
- **All of Linux: the state written with no lock, and a waker that finds the thread still queued only turns it back to Running** (`ttwu_runnable()`). Saves a switch when the wake is quick, and lets interrupts stay on. Every wait would have to be a loop that looks at its condition again, the state would be written by two CPUs, and a block could end without a switch. Joining a wait queue needs locks anyway. The turning back alone can be added later, on a measurement.
- **For the weight, wait for `on_cpu` in place of asking the run queue.** One line, and right today (`weight-waits`). Wrong with `sched_delay_dequeue`, where a sleeper stays queued after it has left its CPU.
- **Zircon: the lock handed across the switch.** Left on 2026-12-23: it put a PI lock on every preemption.

## Decisions
| Decision | Options | Recommendation | User's prediction | Decided |
|---|---|---|---|---|
| When a blocking thread lets go of its PI lock; revises 2026-12-23 | once it has decided; at the switch, as now | once it has decided | None | once it has decided (2026-12-24) |
| What says that a thread is on a run queue, for a weight change | the run queue; its state, after waiting for `on_cpu` | the run queue | None | the run queue (2026-12-24) |
| A wake that finds the thread not yet switched out | waits; turns it back in place | waits, and measure | None | |

## Testing and verification
`model.py` beside this file explores every interleaving of two CPUs, two threads, and the others of one scenario at a time; `--deep` has three of them at once, and three threads. All of it passes in 20 seconds, and each rule taken away fails:

| Taken away | What the model finds |
|---|---|
| a waker waits for `on_cpu` | a thread queued by its waker while the CPU it ran on still counts it |
| interrupts off to the switch | a deadlock with a timeout on the same CPU |
| the kill looked for under the PI lock | a thread blocked with a kill pending |
| the weight asks the run queue | a run queue's total that no longer adds up |
| a steal skips, a mover and a reaper wait for `on_cpu` | a pick of, or a free under, a running thread |

It assumes sequential consistency and leaves out wait queue locks and the give-way of chain locks, which this does not change, and the timer queue lock, for which I5 rests on reading the code. The order that the code needs is there already: `m_on_cpu` is cleared with release and read with acquire.

In the kernel, before each step:
- Step 1: `BlockWeight.*`. A thread writes itself asleep with interrupts off, another CPU changes its weight, and the run queue's total has to be zero once nothing is on it. Failed before the step.
- Step 4: `AParkTakesItsTransactionOffTheCpuAndBringsItBack` becomes a test that a parked thread leaves none; `AGuardOnAChainLockIsATransaction` loses its half about a reschedule.
- Both configurations, one, four and eight CPUs, and the mutex, PI chain and scheduler stress tests.
- The time of a block and a wake between two threads, before and after. `benches/kernel/sched/switch_bench.cpp` measures only a yield, so this needs a case of its own. Expected: not slower. It has not been measured.

## Open questions
- `sched_delay_dequeue` has no wake for a thread whose dequeue was delayed (`attach_thread()` would queue it twice), picks one as if it were runnable, and can delay an exit. Not made worse here; to be settled before the option is turned on (`docs/repairs/261103/kernel-task-sched.md`, item 17).
