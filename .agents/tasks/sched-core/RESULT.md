# sched-core: S1 to S6

**Date**: 2026-12-23

## Delivered
On branch `refactor/sched-core`: S1 (`35ea60d0b`), `Scheduler::with_target_rq()` / `with_thread_rq()`; S2 (not committed): `set_cpu_affinity()` moves queued and running threads, and `Placement` replaces the transient state and `curr_cpu`; S3 (not committed): `RunQueueGuard` charges, and the skip-clock protocol is gone; S4, first half (not committed): `preempt_if_needed()` is the one place that decides a reschedule for a wake, a move or a change of weight; S5 (not committed): `on_cpu` replaces the PI lock hand-off; S6 (not committed): `Balancer` split from the scheduler. Records in `docs/changes/261222/kernel-task-sched.md`.

## Verification
`WakePlace.*` and `Affinity.*` failed before, pass after; `Placement.*` did not compile before; `Charge.*` failed before. `./ours test`: dbg 48 passed / 5 skipped, rel 46 / 8, host 198, ktest 183 / 40 skipped, 0 failed (Fair build: 205 / 18 skipped). `switch.bench`, Fair, dbg: 20.0 µs before S3, 15.0 µs after. clang-tidy: nothing in the changed files.

## Deviations from the design
The design first sketched a returned guard; `with_thread_rq` / `with_target_rq` take a callback, as `Guard` cannot be returned. S3 has to decide where the charge-once and send-after-unlock of the guard live.

S2 was split in two, and `Placement` leaves the queued bit to the disciplines: see `DESIGN.md`.

## Found along the way
Repair item 26's check was already in the code; what remains is its test (`docs/repairs/261103/kernel-task-sched.md`). 260903 scheduler item 6 (spin with no exit) is closed by the same change.

## Not done
S4's second half (not committed) keeps a running thread that is picked again. Left of the design: the rename to `evaluate_preempt` and the reason arguments, which change `fair.cpp`; repair items 22 and 23. The verification of S4's second half, S5 and S6 is in their change entries.
