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

## A woken thread is placed near the CPU it was last on (2026-12-24)

**Files**
- `balancer.cpp`, `balancer.hpp` — `select_target_cpu()` ranks by `pick_near()`
- `kernel/tests/balancer_test.cpp` — four `Balancer.AWokenThread*` tests

**Symptom**
A thread woken on an idle machine ran on CPU 0 whatever it had run on before; so did one woken when every CPU held as many threads.

**Cause**
The choice was the fewest threads alone, and of equals the first of the mask. Where the thread had been did not enter, so its cache and its node's memory were thrown away for nothing.

**Change**
The CPU it was last on if idle, else the first idle CPU of that CPU's tiers, else the fewest threads, the nearer of equals, another node only for two fewer. A thread that never ran starts from the calling CPU. A move for a new affinity or an offline CPU goes through the same choice.

**Reference**
Zircon `Scheduler::FindTargetCpu()` with its `CpuSearchSet` (`zircon/kernel/kernel/scheduler.cc`, local checkout). Linux `select_task_rq_fair()` chooses between the waker's CPU and the last one first (name from memory).

**Verification**
The four tests failed before the change and pass after: two on four CPUs, all four on the four-node machine of eight. The rest is in the commit.

**Deliberately not done**
No placement from the waker for a synchronous wake. No count of the wakes that move a thread.

**How it was found**
None

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is a CPU of another node taken only for two threads fewer, but an idle one at once?
2. Why does a thread that never ran start from the calling CPU?
3. Why may the counts be read without the run queue locks?
