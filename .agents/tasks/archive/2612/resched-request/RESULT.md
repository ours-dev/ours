# resched-request: a CPU's request to reschedule belongs to the CPU, and a wake carries it out

**Date**: 2026-12-31

## Delivered

T-0071, in the commit that carries this file. What changed and why: `docs/changes/261231/kernel-task.md`.

## Verification

- `./ours check`: clean.
- `./ours test --all`: dbg 53 passed, rel 59, host tests 255, kernel tests 380, the debugger's check, no failures.
- On one CPU: 260 passed, 139 skipped, no failures. With the `numa` profile: 395, no failures.
- The kernel under UBSan: dbg 53, rel 59, kernel tests 380, no failures.
- Eight touched suites 10 times on 4 CPUs: no failures.
- `ktest sel=all repeat=2`: only the two tests of T-0088 fail.
- The first six `WakePreempt` tests failed on the old code.

## Deviations from the design

None from DESIGN.md. From the ticket: the request is a CPU-local flag of its own and not a member of `Scheduler`; `process_pending_signals()` is renamed to `process_pending_work()`, since it does more than signals.

## Found along the way

- Page tables gave out and took back frames under their lock with preemption on. A wake by the memory watcher there could switch away with the lock held. Those scopes hold preemption off.
- `Preempt.SlicesEndAtTheDeadline` allowed one pick for each switch of a hand-off. A wake is a pick of its own once it is carried out, so the bound counts both.
- The debugger's `cpus` took a zero canary for a CPU that does not exist. Whether an unused CPU's `Scheduler` has one depends on which file's initializer runs first. It asks the kernel's mask of possible CPUs.

## Not done

- No test raises a request between a system call's last look and SYSRET: interrupts are off there.
