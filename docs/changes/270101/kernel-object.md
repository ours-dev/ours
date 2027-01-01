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
