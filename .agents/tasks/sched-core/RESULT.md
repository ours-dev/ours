# sched-core: step S1, one way to a remote run queue

**Date**: 2026-12-22

## Delivered
S1 only, on branch `refactor/sched-core`, not committed. `Scheduler::with_target_rq()` / `with_thread_rq()`; record in `docs/changes/261222/kernel-task-sched.md`.

## Verification
`WakePlace.*` failed before, passes after. `./ours test`: dbg 48 passed / 5 skipped, rel 46 / 8, host 198, ktest 176 / 40 skipped, 0 failed. clang-tidy: nothing in the changed files.

## Deviations from the design
The design first sketched a returned guard; `with_thread_rq` / `with_target_rq` take a callback, as `Guard` cannot be returned. S3 has to decide where the charge-once and send-after-unlock of the guard live.

## Found along the way
Repair item 26's check was already in the code; what remains is its test (`docs/repairs/261103/kernel-task-sched.md`). 260903 scheduler item 6 (spin with no exit) is closed by the same change.

## Not done
S2 to S6 (`DESIGN.md`). D2 and D3 are open.
