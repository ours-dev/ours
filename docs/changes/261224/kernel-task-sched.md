# kernel-task-sched changes

## The Balancer is nested in the Scheduler and keeps its own timer (2026-12-24)

**Files**
- `balancer.hpp`, `balancer.cpp` — `Scheduler::Balancer`, with `balance_if_due()` and `m_next_balance`
- `scheduler.hpp`, `scheduler.cpp` — the timer goes; `with_target_rq()` is defined in the source
- `thread.hpp` — one friend declaration goes
- the callers, tests and `steal_bench.cpp` — the new name

**Symptom**
None. S6 split out the choosing but left the time of a CPU's next balance in `Scheduler`, and `Balancer` with no state.

**Cause**
The split was made along the functions, not along what each side keeps.

**Change**
As `Pi`, the class is declared in `Scheduler`; unlike it, it is defined in a header, as the idle thread and the tests call it. A nested class reaches its enclosing class's private members and those of a friend of it, so both `friend class Balancer` go and nothing more can be reached than before. The state is a per-CPU object of its own, `Balancer::Current`. A by-value member of `Scheduler` was rejected: the whole definition would have to be in `scheduler.hpp`. `with_target_rq()` names `Balancer`, which the header only declares, and had no user outside `scheduler.cpp`, so it is defined there.

**Reference**
`Scheduler::Pi` here. Linux keeps `rq->next_balance` in the run queue; this keeps it with the code that reads it.

**Verification**
`./ours build` on both disciplines, with the tests renamed first and failing to compile; clang-tidy reports nothing on the changed lines. `gen_api_docs.py` reports three complaints about the comment of `CpuLocal::Current::get()`, where only a name changed.

**Deliberately not done**
`pull_queued()` stays in `Scheduler`, which holds the run queue lock. No mask of overloaded CPUs, which has no user.

**How it was found**
None

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does removing the two friend declarations not take any access away?
2. Why could `Scheduler` not hold a `Balancer` by value with the definition in `balancer.hpp`?
3. Why can the time of the next look be read and written with no lock?
