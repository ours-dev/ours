# resched-request: a CPU's request to reschedule belongs to the CPU, and a wake carries it out

**Date**: 2026-12-31
**Status**: Implemented

## Problem

Ticket T-0071. The request "this CPU must pick a thread again" was a bit in the running thread's `PreemptionState`, next to the counts that hold preemption off. Whoever set the bit relied on some scope of its caller to look at it later:

- `Event::signal()` and `Semaphore::post()` opened no such scope. The woken thread waited for the next interrupt, which may be far away on a CPU without a tick.
- `WaitQueue::notify_all()` opened one per waiter, so the first waiter that outranked the waker ran while the others were still queued.
- A charge from another CPU that ended a slice set the bit in a thread of that CPU and told nobody.
- A timeslice extension held preemption off and nothing ended it.

## Goals and non-goals

- A woken thread that outranks the waker runs before the waking call returns.
- All the waiters of one wake are ready before any of them runs on this CPU.
- A request made for another CPU reaches it.
- A caller of a wake follows no protocol.
- Not a goal: what the fair discipline answers when it is asked to pick.

## Design

**Where the request is.** `RescheduleRequest`, one flag for each CPU, written only by its CPU. The thread keeps its two disable counts, the extension, and the IPIs it has still to send.

| Event | The flag of this CPU | Another CPU |
|---|---|---|
| a wake or migration puts a thread ahead of the running one | raised | IPI, whose handler raises it there |
| a charge ends the running thread's slice | raised | the same |
| the preemption deadline passes | raised | - |
| a pick | cleared, under the run queue lock | - |

**Who carries it out.** A request made in a thread is made with preemption held off, which `reschedule_mask()` asserts, so the end of that scope looks at it. The exception is a charge under the run queue lock alone. For it, and for an interrupt that came in between, the last look is on the way back to user mode: `process_pending_work()`, with interrupts off.

| Preemption is | A raised request |
|---|---|
| on | is taken where it is looked at: the end of a scope, the end of an interrupt, the return to user mode |
| held off by a scope | waits for the scope's end |
| held off by an extension | waits until the extension has run out |

**A wake.** `WaitQueue::notify_one_with(status, step)` and `notify_all_with()` own the order: preemption and eager reschedules off; the queue's lock; `step`; the waiters off the queue, each with its status; the lock dropped; each thread made ready under its PI lock; preemption on. `step` is where an event latches its result, a semaphore counts a unit, and a ring moves its wake count. The queue is not touched after its lock is dropped, so a waiter may free it.

**Under a spin lock.** The end of a wake may switch. A caller that holds a spin lock therefore holds preemption off as well (`IrqSaveAndPreemptDisable`), as the rule in `spin_lock.hpp` has it. `WaitQueue::assert_may_notify()` checks that at every wake, and at every allocation and release of frames, which wake somebody only when memory is short.

**The extension.** It counts from the first request to preempt the thread, not from when it was set. The CPU's preemption deadline is then set to its end, and the interrupt at that deadline finds it run out. So it costs at most its length, however long the thread runs undisturbed.

Locks: as before. The wait queue's lock is dropped before a PI lock is taken.

## Alternatives considered

- A self-IPI whenever a wake ends with interrupts off, in place of the rule about spin locks. Each wake in such a scope would pay an interrupt, and the rule exists.
- The flag in `Scheduler`, under its lock. An interrupt handler would need the lock to ask, and the end of every scope to look.
- Removing the extension. `Mutex::acquire_common<true>` and `CriticalMutex` are written for it.

## Decisions

None beyond the ticket, which the user confirmed.

## Testing and verification

Suite `WakePreempt`. See the change record.

## Open questions

None.
