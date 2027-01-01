# thread-life: a thread is on its own stack, is known by its callbacks, and gives up what it owns before it is Dead

**Date**: 2027-01-01

## Delivered

T-0072, in the commit that carries this file. What changed and why: `docs/changes/270101/kernel-task.md`.

## Verification

- `./ours check`: clean. `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 390, no failures.
- On one CPU: 269 passed, 140 skipped, no failures. With the `numa` profile: kernel tests 405, no failures. The kernel under UBSan: 390, no failures.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail. The touched suites 10 times on 4 CPUs: no failures.
- On the code before: the 8 tests of `ThreadLife` fail, and 150 of CPU 0's 150 idle samples are less than 3 frames deep.

## Deviations from the design

None from DESIGN.md. From the ticket:

- The boot CPU's scheduler has its idle thread as the running one from `task::init()` on; only the CPU's current thread stays the boot thread until `become_idle()`.
- Each state but Ready and Running is written under the PI lock. Those two are exchanged under the run queue's lock, as T-0070 settled.

## Found along the way

- T-0090: the count of spin locks held was read on a CPU the thread had left. Fixed in a commit of its own.
- A test that waits for another thread to be Running never sees it on one CPU. `Sleep.SuspendBeforeDeadline` has the thread say so itself.

## Not done

- A user thread that was never started is not ended by `kill()`: its kernel thread is made and started in one step.
- No test overflows the boot CPU's idle stack into its guard page.
