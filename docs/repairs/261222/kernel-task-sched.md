# kernel-task-sched outstanding repairs

## 1. Under Fair, a thread that changes its CPU starts a request anew

**Severity**
Low: under Fair only, which is not the default discipline, and only for a thread that is moved in the middle of a request. Its deadline moves out by what it had used of the request, at most one request.

**Symptom**
From reading, not seen in a run. A waiting thread that an idle CPU pulls to itself, or that is moved because its CPU goes offline, comes into the new queue with a whole request, though it had used a part of one. It then waits behind threads whose deadlines its own came before.

**Cause**
`Scheduler::deactivate_thread()` and `Scheduler::activate_thread()` move a thread with `EnqueueOptions::Migrated` and without `Restore`. `Fair::adjust_vlag()` goes on with a request only for `Restore` (`kernel/kernel/task/fair.cpp`). What is left of the request is recorded at every dequeue already (`FairState::request_left`), as service, so it means the same on another CPU.

**Change**
In `Fair::adjust_vlag()`, go on with the request for `Migrated` too. In the comments of `Fair::start_request()` and `FairState::request_left`, say so.

**Reference**
Linux `dequeue_entity()` (`kernel/sched/fair.c`) keeps the deadline relative to the virtual time for every dequeue that is not a sleep, and the feature is named for this case: "Preserve relative virtual deadline on 'migration'" (`PLACE_REL_DEADLINE`, `kernel/sched/features.h`).

**Acceptance**
A ktest under Fair moves a waiting thread to another CPU in the middle of a request and sees as much of it left. `steal.bench` under Fair is no slower. `python3 .agents/skills/verify/scripts/boot_check.py --out out/pi-fair` passes.
