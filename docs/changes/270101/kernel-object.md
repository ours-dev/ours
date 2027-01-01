# kernel-object changes


## Title: a kernel handle is counted, a wait through a revoked handle is refused, and a dispatcher's class is not its ABI type (T-0075) (2027-01-01)

**Files**
- `kernel/object/include/ours/object/handle.hpp`, `kernel/object/handle.cpp`, `kernel/object/include/ours/object/dispatcher.hpp`, `kernel/object/dispatcher.cpp`: the holders of an object, and the waits on it
- `kernel/object/include/ours/object/types.hpp`, `kernel/object/dispatcher_dispatch.cpp`, and the interrupt dispatchers: classes, families and ABI types
- `kernel/object/pager_proxy.cpp`, `pager_dispatcher.cpp`: when a port is told of a VMO
- `kernel/object/thread_dispatcher.cpp`, `process_dispatcher.cpp`, `exceptionate.cpp`, `exception_dispatcher.cpp`: the start of a thread, and who holds an exception
- `kernel/object/wait.cpp`, `port_dispatcher.cpp`, `kernel/include/ours/time/timer.hpp`: finite deadlines
- `kernel/lib/syscall/`, `kernel/lib/userabi/`, `kernel/lib/event_ring_k/`: the callers
- `system/public/ours/syscalls/`: what `object_wait_one` and `port_wait` promise
- `kernel/tests/thread_start_test.cpp` (new), `dispatcher_test.cpp`, `handle_revoke_test.cpp`, `pager_test.cpp`, `interrupt_line_test.cpp`, `system/app/shell/shell_tests.cpp`, and the tests and benches that named the old interface

**Symptom**
- A wait through a handle whose badge was being revoked could still queue a packet, when the signal was up already.
- `pager_create_vmo` with an out-pointer that cannot be written left a Complete packet on the program's port, for a VMO it never got.
- `object_wait_one` and `port_wait` refused every deadline but 0 and INSTANT_INFINITE.
- Five places worked around a `KernelHandle` that ended objects other handles still named.

**Cause**
- `KernelHandle` ran `on_zero_handles()` when it went and was not in the handle count. Any `Arc` became one by conversion.
- The object got the handle as `void const *`, so the badge was asked after the attach, when the packet was gone.
- A pager's proxy owed Complete from its creation, and not from the time a program had the VMO.
- One `ObjectType` meant one dispatcher class, so the two interrupt classes sat behind a table of function pointers.

**Change**
- `KernelHandle` is a holder like a handle. It comes from `Dispatcher::adopt_new()` alone, and becomes a `Handle` in its place in the count. `Handle::make_from_existing()` makes one more. `on_zero_handles()` runs at 1 to 0 and is private to the base.
- `bti_pin` keeps a holder across its attempt, and so does the thread that delivers an exception. A process is listed by its job from its creation, with its creator as its holder. `discard_handle_close()` and `is_unpublished()` are gone.
- A wait is attached through the `Handle`. The object asks for a revocation under its lock, before its signals.
- `DispatcherKind` is a class's own index. Several final classes may share an ABI type and a family base.
- A pager's VMO is announced in the last step of `publish()`. The proxy knows its pager by a `Weak`.
- A thread's start makes the kernel thread with no lock held, and takes the process's lock once. A refused start ends the kernel thread, which has never run.
- `time::Deadline::from_instant()` reads a program's deadline for every wait.
- A system call looks at its handles before its arguments.

**Reference**
Zircon: `KernelHandle`, `Dispatcher::AddObserverLocked()`, `ProcessDispatcher::AddInitializedThread()`, `ThreadDispatcher::MakeRunnable()`.

**Verification**
- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 410, no failures.
- On one CPU: 288 passed, 142 skipped, no failures. With the `numa` profile: kernel tests 426, no failures. The kernel under UBSan: 410, no failures.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail.
- On the code before: the shell's checks of the pager's port and of finite deadlines on both waits fail. The kernel tests of the new interface do not build there.
- `Balancer.AThreadLetOntoAnIdleCpuIsTakenWithoutBeingProdded` failed once in an earlier run, while another build had the machine, and in none of the eight since.

**Deliberately not done**
- `make_from_existing()` still makes a handle to a task without one. The ticket would refuse it, and then `object_get_child` could not reach a running process whose handles are closed.
- `channel_write` reads its handle array before it resolves its channel, as before.

**How it was found**
By reading, in the design review of `kernel/`.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why does a thread that sends an exception keep a holder until the send has succeeded, and what would its failure mean without one?
2. Why is it enough to ask for the revocation under the object's lock, when the revoker sets the flag without it?
3. Why may a job, a process or a thread get a new handle after its last one was closed, and a channel end may not?

## Title: an event ring is one object, a handle is sent in two phases, and a badge knows its calls (T-0076, T-0052) (2027-01-01)

**Files**
- `kernel/object/event_ring_dispatcher.cpp`, `event_ring_entry.cpp` (new), `ring_waiters.cpp` and their headers: the ring, and how its submissions are delivered
- `kernel/object/include/ours/object/event_ring_reservation.hpp`, `pending_call.hpp`, `reply_name.hpp` (new): a slot set aside, a call not answered yet, and its name
- `kernel/object/badge.cpp` (new), `endpoint_dispatcher.cpp`: a badge's calls, an endpoint's workers
- `kernel/object/handle_table.cpp`, `handle.cpp`: the exchange of handles between tables
- `kernel/object/interrupt_dispatcher.cpp`, `timer_dispatcher.cpp`, `kernel/lib/syscall/`: on the reservation and the ring
- `kernel/lib/event_ring_k/`: gone. `kernel/lib/ecs_cap/`: in `system/lib/`
- `system/public/ours/event_ring.hpp`, `system/lib/event_ring/`, `svc_coro/`, `ecs_cap/`: `ustl::Result`
- `system/lib/ustl/include/ustl/collections/static_vec.hpp`: a new vector writes its size only
- `kernel/tests/event_ring_test.cpp` and the tests and benches that named the old interface

**Symptom**
- After a refused chain, a ring that it would have moved put the handles sent to it into the table of the process that never got it (T-0052).
- While a chain was prepared, threads of the receiver could use its handles.
- The 65th event ring could not be made.
- A service that attached its next worker before it detached the last still refused messages.
- `uandle_mint` took the name of a reply for a handle.

**Cause**
- Ring state lived in a table above `kernel/object`, so the objects it concerned could not hold it and reached it through callbacks.
- Handles were delivered first and taken back on failure.
- Senders read the endpoint's list without a lock while it was compacted.

**Change**
- `EventRingDispatcher` is the ring: queues, calls, waiters and locks. It is made once and never used for a second ring.
- An `EventRingReservation` is the right to one or more completions. Interrupts, timers, pending calls and the steps of a chain hold one.
- A chain is prepared, which nobody can see, and then committed with every handle table concerned locked.
- A `Badge` lists its pending calls. A revocation ends those and looks at no others.
- An endpoint holds its rings by `Weak`, under a lock.
- The name of a reply answers `AccessDenied` to `uandle_mint`, `uandle_duplicate` and `uandle_revoke`, and is no handle to anything else but `uandle_close`.

**Reference**
Linux io_uring: `struct io_ring_ctx`, one for each ring. Otherwise this project's own design.

**Verification**
- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 423, no failures.
- On one CPU: 301 passed, 142 skipped, no failures. With the `numa` profile: kernel tests 439, no failures. The kernel under UBSan: 423, no failures.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail.
- On the code before, four tests fail: a ring moved by a refused chain delivered to the server's table (T-0052); the 65th ring could not be made; 8 of 63,311 messages to a service that replaces its workers were refused; a thread of the receiver found the handle of a refused chain 566,482 times in 1,311,105 looks. The backpressured move passed there already, since that path returned the handle itself.
- `ipc.bench`, emulated, both trees in turn, medians: one call 4.2 to 5.7 us, 16 in a batch 0.96 to 1.20 us a call, 32 clients 1.62 to 1.96, two workers 2.19 to 3.36, a 4 KiB payload 9.3 to 12.6, a session's life 4.4 to 3.8. Guest instructions of one call: 3,211 to 4,341.

**Deliberately not done**
- The limit is 4,096 rings at once, from the 12 bits a reply's name has for its ring.
- The third more that a call costs is left. It pays for the endpoint's lock and the badge's.

**How it was found**
By reading, in the design review of `kernel/`. The tests above reproduced it.

**The user's prediction**
None.

**Three questions you should be able to answer**
1. Why may the completion of a moved handle be queued before the handle is in the receiver's table?
2. Why does an endpoint have to ask whether its rings are open while it holds its lock?
3. Why does an interrupt need only one slot, however often it fires?
