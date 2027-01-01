# thread-life: a thread is on its own stack, is known by its callbacks, and gives up what it owns before it is Dead

**Date**: 2026-12-31
**Status**: Implemented

## Problem

Ticket T-0072. Four faults in the two ends of a thread's life:

- The boot CPU went on as its idle thread without leaving the boot stack, so that idle thread's record of its stack was wrong, and its guarded stack was never used. The boot thread stayed on the list of threads for good.
- `task::Thread` held an `Arc<ThreadDispatcher>` and a `PendingDeletions *`: the scheduler's layer knew the object layer by name. A page fault asked the process for the address space while the switch loaded the thread's own.
- `State` was a set of bits read without a rule, and a thread that was never started could not be ended: a kill started it, and it ran its entry.
- A thread that exited while it owned wait queues left them pointing at its memory. Nothing stopped it from being given one as it exited.

## Goals and non-goals

- Every thread runs on the stack it records, from its first instruction to its last.
- `kernel/kernel/task` names nothing of `kernel/object`.
- Each state says one thing, and who may write it is checked by the compiler where a lock decides it.
- Not a goal: ending a user thread that was never started. Its kernel thread is made and started in one step.

## Design

**Boot.** `task::init()` makes an idle thread for each CPU, and each CPU's scheduler has it as the running one from then on. The boot CPU meanwhile goes on as the boot thread, which its scheduler never learns of and which keeps preemption off for life. At the end `Thread::Current::become_idle()` marks the boot thread Dead, takes it off the list and switches to the idle thread. That one enters `IdlePowerThread::run()`, as a started CPU does, and turns interrupts and preemption on there. The idle thread holds its own count of preemption from its making until `run()`.

**State × operation**, each change under the thread's PI lock but for Ready and Running, which the scheduler exchanges under its run queue's lock:

| From \ by | `resume()` | `suspend()` | `kill()` | a wake | itself |
|---|---|---|---|---|---|
| Initial | Ready; a pending suspend stays | signal only | Dead, let go of | - | - |
| Ready, Running | withdraws a suspend | signal | signal | - | Parked, Suspended, Dying |
| Parked, interruptible | withdraws a suspend | signal, Ready | signal, Ready | Ready | - |
| Parked, not interruptible | withdraws a suspend | signal | signal | Ready | - |
| Suspended | Ready | signal | signal, Ready | - | - |
| Dying | nothing | nothing | nothing | - | Dead |
| Dead | nothing | nothing | nothing | - | - |

- The trampoline looks at the signals ahead of the entry: Kill ends the thread there, Suspend parks it there.
- A sleep is Parked on no queue. `WaiterState::is_asleep()` tells it from a thread that a wake has taken off its queue and not made ready yet.
- A thread killed before its start has no switch off it to let go of it, so the kill does, with no lock held.

**Exit**, with interrupts and preemption off after the callbacks, which may block:

1. Dying, under the PI lock.
2. `OwnedWaitQueue::disown_all_queues()`.
3. Dead, under the PI lock, with no queue left.

`lock_for_owner_replacement()` reads the new owner's state under that owner's PI lock. Before step 1 the queue is given and step 2 takes it back; after it, it is refused. `assign_owner()` answers BadState. A park leaves the queue without an owner.

**Callbacks.** `task::UserThreadCallbacks` is an abstract class; the thread keeps a raw pointer. A dispatcher may have no vtable, so `ThreadDispatcher` has a member that implements it, and that member owns the kernel thread's reference to the dispatcher. `on_destroy()`, the last thing `Thread::destroy()` does, gives it back. `attach_user_thread()` names the callbacks and the address space together, so the switch and the page fault read one field.

**Slots.** A thread that deletes objects keeps a list of them for its length, kernel threads too. The thread has a slot per `ThreadSlot`; the type kept there names its slot, so a read cannot ask for the wrong type.

Locks: the process's, the dispatcher's, the kernel thread's PI lock, the run queue's. The list of threads is taken inside the PI lock.

## Alternatives considered

- The boot CPU's idle thread adopts the boot stack. It has no guard page, and lies in the image.
- `UserThreadCallbacks` as a base of `ThreadDispatcher`. Dispatchers are told apart by a tag and have no vtable, which `Dispatcher` asserts.
- `Sleeping` kept as a state. Every place that asks whether a thread waits had to name both.
- A flag "may own queues" beside the state. Dying says it, and a flag can disagree with it.

## Decisions

None beyond the ticket, which the user confirmed.

## Testing and verification

Suites `ThreadLife` and `SamplerIdle`. See the change record.

## Open questions

None.
