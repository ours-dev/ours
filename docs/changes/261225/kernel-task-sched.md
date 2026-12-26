# kernel-task-sched changes

## The scheduler is a root and one child per discipline behind IScheduleOp (2026-12-25)

**Files**
- `schedule_op.hpp` — new: `IScheduleOp`
- `fair_scheduler.hpp` — new: `FairScheduler`
- `run_queue.hpp` — `CpuSlot`; `RunQueue` is Fair's queue and a view of the CPU
- `schedule.hpp` — `class Schedule` removed
- `scheduler.hpp`, `scheduler.cpp`, `scheduler_pi.cpp` — the lock, `CpuSlot` and the children; dispatch through them
- `init.cpp` — a comment naming a moved field
- `scheduler_test_access.hpp`, `tools/ours/emu/lldb_ours.py` — read the moved members

**Symptom**
Latent, cannot be triggered today. A second discipline would have been handed the whole run queue, the other's queue and the lock included, and added a case to eleven switches.

**Cause**
One object held the lock, the CPU's facts and Fair's queue, so whatever was given its own queue was given everything.

**Change**
Before: `Schedule::enqueue_thread(discipline, run_queue, thread, options)`, a switch to a static function. After: `op_of(discipline).enqueue_thread(thread, options)`, a virtual call on a child that owns its queue. The lock moved from `RunQueue` to `Scheduler`. Rejected: a `concept` and `ustl::Dyn` (the user chose a base class); moving Fair's functions into `FairScheduler` (it rewrites `fair.*`).

**Reference**
Linux `struct sched_class` and `struct cfs_rq` under `kernel/sched/core.c`.

**Verification**
`./ours test --all --force` before and after: both boots, 240 host tests and 282 kernel tests passed, 18 skipped. `./ours check` passes. A probe that reaches `op_of()` or `m_ops` without the lock is refused by `-Wthread-safety`. Cost, QEMU TCG with 2 CPUs: guest instructions per `Thread::Current::yield()` (`switch.bench`, dbg.1, 30 intervals) median 1665 to 1716, minimum 1664 to 1715; `preemptdeadline.bench` hand-off under `-icount`, 4811 to 4907 ns a switch. `yield()`'s static closure has 13 indirect calls where it had none; its byte count no longer includes `Fair` and is not comparable. Not measured: hardware.

**Deliberately not done**
No `next_event()` on `IScheduleOp`: a child will need to say when it wants a pick while another's thread runs, once a Deadline discipline exists, and until then no implementation would answer and no test could reach the call. No `DeadlineScheduler`. `fair.*` is unchanged, so `RunQueue` remains as the view `Fair` takes.

**How it was found**
None

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is the run queue lock the root's and no child's?
2. What can `Fair` still ask of the CPU, and why is that not a call to `Scheduler`?
3. Why must a Deadline child be asked about the next pick while a Fair thread runs?
