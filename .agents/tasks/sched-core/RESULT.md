# sched-core: S1 to S6

**Date**: 2026-12-23

## Delivered
On branch `refactor/sched-core`: S1 (`35ea60d0b`), `Scheduler::with_target_rq()` / `with_thread_rq()`; the rest in `5b0b0487e`: S2, `set_cpu_affinity()` moves queued and running threads, and `Placement` replaces the transient state and `curr_cpu`; S3, `RunQueueGuard` charges, and the skip-clock protocol is gone; S4, `preempt_if_needed()` decides the reschedule, `evaluate_preempt()` is the discipline's one question, and a running thread picked again stays; S5, `on_cpu` replaces the PI lock hand-off; S6, `Balancer` split from the scheduler. After them, a waiting thread wakes an idle CPU and a busy CPU looks for a busier one. Records in `docs/changes/261222/kernel-task-sched.md`.

## Verification
`WakePlace.*` and `Affinity.*` failed before, pass after; `Placement.*` did not compile before; `Charge.*` failed before. `./ours test`: dbg 48 passed / 5 skipped, rel 46 / 8, host 198, ktest 183 / 40 skipped, 0 failed (Fair build: 205 / 18 skipped). `switch.bench`, Fair, dbg: 20.0 µs before S3, 15.0 µs after. clang-tidy: nothing in the changed files.

After `5b0b0487e`: one CPU passes; four nodes passed after a test that assumed one node was fixed; eight CPUs fail `Balancer.ABusyCpuTakesFromABusierOne` alone, which was repair item 22, fixed afterwards on 2026-12-23. Counts and the limits of these runs are in the last change entry.

The baseline was merged in `7101df7ad` and `fbe4e9834`, keeping `on_cpu` over the chain lock hand-off; the merge commit has its verification.

## Deviations from the design
The design first sketched a returned guard; `with_thread_rq` / `with_target_rq` take a callback, as `Guard` cannot be returned. S3 has to decide where the charge-once and send-after-unlock of the guard live.

S2 was split in two, and `Placement` leaves the queued bit to the disciplines: see `DESIGN.md`.

## Found along the way
Repair item 26's check was already in the code; what remains is its test (`docs/repairs/261103/kernel-task-sched.md`). 260903 scheduler item 6 (spin with no exit) is closed by the same change.

## Not done
Reason enums for enqueue and dequeue, and a guard that collects reschedule requests: see `DESIGN.md`. Repair item 23, only the busiest CPU of a tier is tried, and item 39, a look made from a preemption counts the waker.
