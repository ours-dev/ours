# counted-handles: a kernel handle is counted, a wait through a revoked handle is refused, and a dispatcher's class is not its ABI type

**Date**: 2027-01-01
**Status**: Implemented

T-0075.

## Problem

- `KernelHandle<T>` runs `on_zero_handles()` when it goes, but is not in the object's handle count, and any `Arc` turns into one. Around an object that has other handles, its destructor announces an end that has not come. Five places work around that.
- A wait is attached through a handle passed as `void const *`, so the object cannot ask whether the handle's badge was revoked. The handle table asks after the attach. A signal that was already up has queued its packet by then.
- A dispatcher class and an `ObjectType` are tied one to one. Interrupts have two classes, so the second dispatch is a table of function pointers, and destruction has a special case.
- A pager's proxy sends Complete for a VMO that no program was given. A thread's start allocates a stack under its process's lock. Two waits refuse a finite deadline.

## Goals and non-goals

- The handle count is the number of holders, and `on_zero_handles()` runs when it goes from 1 to 0, and only then.
- Nothing reaches a port or a waiter through a handle whose revocation has begun.
- A dispatcher class is found by its own index; any number of classes may have one ABI type.
- Not a goal: `EventBroker` (T-0076).

## Design

**Holders.**

| Who | How it is made | Count |
|---|---|---|
| `KernelHandle<T>`, the kernel's own holder | `Dispatcher::adopt_new()`, for an object nobody holds | 0 to 1 |
| `Handle` from a `KernelHandle` | `Handle::make()`, which takes it | stays |
| one more `Handle` | `Handle::make_from_existing()`, `clone()`, `mint()` | one more |

Both drop their count through `Dispatcher::drop_handle()`, which calls `on_zero_handles()` at 1 to 0. `make_from_existing()` refuses an object that lost its last holder, except a task: a job, a process or a thread lives on without a handle, and a parent can hand out a new one.

**What the workarounds become.** `bti_pin` keeps its `KernelHandle` beside the program's handle and unpins before it drops either. A process is listed by its job with its first holder in place, so a job has nothing to hide. A thread that delivers an exception holds it while it sends: a send that fails leaves the count at 1 and no answer to take back; a send that succeeds drops the thread's holder, and the handler's close is the 1 to 0.

**Waits.** `attach_observer()` and `attach_port_observer()` take the `Handle`. Under the object's lock they ask `is_revoked()` first, before the signals and before the port. A revoker sets the flag and then takes the same lock to end the waits it finds. So an attach comes first, and the revoker ends its wait, or it sees the flag.

**Classes.** A registry entry names an ABI type, a final class and, where there is one, the family it belongs to. `InterruptDispatcher` is the family of two entries and no entry itself. What the two differ in goes through the class index.

**Pager.** The proxy owes the port a Complete only once its VMO has been announced. `pager_create_vmo` announces it when nothing can fail any more and before the program can use the handle. The proxy knows its pager by a `Weak`.

**Thread start.** The kernel thread is made with no lock held. One step under the process's lock, then the thread's, checks both states and puts everything in place. A start that is refused ends the kernel thread, which has never run.

**Deadlines.** `wait_one()` and `PortDispatcher::dequeue()` take a `time::Deadline`. `Deadline::from_instant()` is the one place that reads an ABI instant.

Locks: process, thread, exceptionate, peer holder, as before. Nothing new.

## Alternatives considered

- `make_from_existing()` that refuses every object without a holder. `object_get_child` of a running process whose handles are all closed would then fail.
- A new exception object for each handler. It needs memory at each step, and the exception's koid would change between handlers.
- The Complete is suppressed when the handle fails to be made, by a call on the failure path. Each later failure path would need the call; announced is the state that has to be reached.

## Decisions

- D1. A process is visible to its job from the time it has a holder, which is a little before its creator's call returns. A debugger that finds it then gets a handle of its own, and the creator's failure no longer ends the process under it.

## Testing and verification

Compile-time checks that no `Arc` or pointer becomes a `KernelHandle`; kernel tests of the count, of a wait through a revoked handle, and of a refused start; shell checks of the pager's port after a bad out-pointer, and of finite deadlines on both waits. Then the full matrix.

## Open questions

None.
