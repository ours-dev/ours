# counted-handles: a kernel handle is counted, a wait through a revoked handle is refused, and a dispatcher's class is not its ABI type

**Date**: 2027-01-01

## Delivered

T-0075, in the commit that carries this file. What changed and why: `docs/changes/270101/kernel-object.md`.

## Verification

- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 410, no failures.
- On one CPU: 288 passed, 142 skipped, no failures. With the `numa` profile: kernel tests 426, no failures. The kernel under UBSan: 410, no failures.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail.
- On the code before: the shell's checks of the pager's port and of finite deadlines on both waits fail. The kernel tests of the new interface do not build there.
- `Balancer.AThreadLetOntoAnIdleCpuIsTakenWithoutBeingProdded` failed once in an earlier run, while another build had the machine, and in none of the eight since.

## Deviations from the design

- The ticket has `make_from_existing()` refuse every object whose count is zero. A job, a process and a thread are let through: a running process whose handles are all closed can still be found through its job, and `object_get_child` has to make a handle to it.
- The ticket names an `Arc<PagerDispatcher>` cycle. The proxy held a plain pointer, cleared under a lock. It holds a `Weak` now, and the argument for the pointer is gone.

## Found along the way

- Several system calls refused an argument before they looked at their handle, and two checks in user space expected that. All but `channel_write` resolve the handle first.
- The test's own kind of interrupt existed to count detaches through the function-pointer table. Its one real check, that a destroy waits for a removal that is still inside the object, runs on a real line.
- Item 1 of `docs/repairs/260928/kernel-object.md` (a start under the process's lock) is solved without the Starting state it thought necessary, because a kernel thread that never ran can be ended.

## Not done

- The server of `routing_checks` and the `pc-ps2` driver could use a finite deadline. Their repair items stay open and say so.
