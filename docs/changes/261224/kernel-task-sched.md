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

## Each CPU's Balancer holds its scheduling domains, and walks them one way (2026-12-24)

**Files**
- `balancer.hpp`, `balancer.cpp` — `m_domains`, `domains()`, `set_domains()`, `first_of_tiers()`
- `scheduler_domains.cpp` — gives each CPU's Balancer its tiers, and nothing else
- `steal_policy.hpp` (was `scheduler_domains.hpp`), `steal_policy.cpp` — the knobs
- `kernel/kernel/task/BUILD.gn` — `sched_domain` is a public dependency of `scheduler`
- the tests, `steal.policy` and `steal_bench.cpp` — the new names

**Symptom**
None. The tiers were a global array behind `domains_of()`, walked by `idle_cpu_for()` and by `steal_work()` each in its own loop.

**Cause**
The table was made before there was a per-CPU object to own it. A third walk, placement by distance, would have been a third loop.

**Change**
The tiers are a member of the CPU's `Balancer`. `first_of_tiers(among, ask)` asks each tier in turn, nearest first, and answers the first answer that is not none; both walks are one `ask`. The knobs, their names, the boot options and the console command are as before. No change of behaviour.

**Reference**
Zircon's per-CPU `CpuSearchSet`, held by its `Scheduler` (name from memory). Linux walks a CPU's `sched_domain`s with `for_each_domain()`.

**Verification**
`./ours build` on both disciplines, with the tests changed first and failing to compile; clang-tidy reports nothing on the changed lines.

**Deliberately not done**
Placement of a woken thread still takes the least loaded CPU whatever its distance. No tier for CPUs that share a cache, which the kernel cannot yet ask about. The tiers still do not follow a CPU that moves node (repair item 35).

**How it was found**
None

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why may one CPU read another's tiers with no lock?
2. Why are the Balancers there when the domains are built?
3. What does a walk do when a tier answers none, and when it answers something?

## The remote steal test is timed by the thread that was taken (2026-12-24)

**Files**
- `kernel/tests/steal_test.cpp` — `Spinner::first_on_thief`, `Round::first_run`

**Symptom**
`Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity` failed CI runs 51613752957 and 51724205813 on the 8 ms bound of the remote round, with 9411 and 9263 us.

**Cause**
The time judged was taken by the test thread, which polls with a 1 ms sleep: it holds how late that thread woke, besides how soon the thief ran. Timers on the runner fire a median of 4 ms late (`docs/repairs/261215/ci.md`). Whether the thief was slow there as well could not be told from the two logs, which held the one number.

**Change**
The thread taken records when it first ran on the thief, and the round judges that. The time of the ask is taken before the call, since a woken thief can run before the call returns. The time the test thread saw is still logged, so a run on a slow host shows both.

**Reference**
None, this project's own test.

**Verification**
`ktest` of this one case on the default machine, 8 runs each. As committed: all pass, 0.26 to 0.34 ms. With the test thread's poll sleeping 9 ms: all pass, 0.28 to 0.42 ms, while the watcher saw it after up to 10.1 ms. With the reschedule request removed from `Scheduler::pull_queued()`: 7 fail, one passes at 2.5 ms.

**Deliberately not done**
The bound stays. A removed wakeup still passes when the halted thief has a timer due within 8 ms; counting the caller's reschedule requests (`IpiService::num_resched_sends()`) would catch it every time.

**How it was found**
The first CI runs that reached the kernel's tests after the check was added.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why did the watching thread's sleep end up in the latency of another CPU?
2. Why is the time of the ask taken before the call and not after it?
3. Which broken kernel would still pass this check now and then?
