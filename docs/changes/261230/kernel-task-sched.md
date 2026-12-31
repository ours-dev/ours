# kernel-task-sched changes

## A busy CPU takes a heavy thread when the gap is a quarter larger than it (2026-12-30)

**Files**
- `kernel/include/ours/task/steal_budget.hpp` — `PullBudget::fits_the_gap()` asks for a gap of 1.25 times the thread's weight, not twice
- `kernel/kernel/task/tests/steal_budget_test.cpp` — threads of unequal weight, the margin, a light thread that comes and goes
- `kernel/tests/balancer_test.cpp` — `Balancer.TwoHeavyThreadsDoNotShareACpuBesideOneOfLightThreads`
- `.agents/skills/kernel-design/references/task.md` — the decision

**Symptom**
Two threads of priority 31 on one CPU and light threads on another of its node, all busy, stayed where they were: each heavy thread had half a CPU, and one default thread alone on the other had a whole one, though it weighs 25.7 times less. Ticket T-0022.

**Cause**
A busy CPU takes a thread that fits what the CPU is short of the mean, or, for the first thread, one that fits the gap between the two loads. "Fits the gap" meant at most half of it. For two threads of weight w beside one of weight 1, on two CPUs, the shortfall and half the gap are both w - 0.5, so no heavy thread ever fits, however large w is.

The half came from thinking in equal threads, where it says "the two differ by two" and is right: with every weight 1 a gap of two is the smallest worth closing. The reason recorded for it, that the sum of the squares of the two loads falls so that nothing goes to and fro, does not need the half. Moving w across a gap g changes that sum by 2w(w - g), which is negative for every w under the whole gap. The rule was tested with equal threads only, so nothing showed the difference.

**Change**
Before: `return !(m_gap < load) && !(m_gap - load < load);`. After: `return !(m_gap < load + load / 4);`.

Rejected: any thread lighter than the gap. It was built and measured first. Equal threads split two and one have a gap of exactly one thread, so any thread awake for a moment on the fuller CPU tips it, and one of the three moves. The quarter leaves room for a light one. What it costs: the bound is 1.25 threads and not one, and two threads one priority above a third (1.225 to 1) may still share a CPU while it has another.

`DeadlineScheduler::balance()` sizes its takes with the same class, by utilization, and follows the same rule.

**Reference**
None, this project's own design.

**Verification**
The tests were written first and failed: the host one that evens out every split of up to three threads of weights 1, 3 and 10 on each of three CPUs, and the kernel one, where both heavy threads were on CPU 3 half a second later. `./ours check` passes. `./ours test`: both images boot, 242 host tests and 88 kernel tests pass, 2 skipped for want of a second node. `--profile numa`: `Balancer.*`, `Steal.*` and `DeadlineBalance.*`, 15 passed, 1 skipped. The new kernel test and the two others for busy CPUs passed 20 runs in a row on four CPUs, and the new one 5 on two.

Migrations in 2 s of three equal spinners on two CPUs, with a thread on each that runs 1 ms and sleeps 4 or 7 ms, four rounds each, QEMU TCG with four CPUs; the test that counted them was not kept:

| Rule | Sleepers of priority 0 | Priority 7 | Priority 15, as the spinners |
|---|---|---|---|
| at most half the gap (before) | 0, 0, 0, 0 | 0, 0, 0, 0 | 5, 3, 6, 7 |
| less than the gap (rejected) | 1, 6, 5, 1 | 9, 5, 3, 3 | 8, 5, 6, 6 |
| 1.25 times the thread (after) | 0, 0, 0, 0 | 0, 0, 0, 0 | 5, 7, 1, 3 |

Not measured: what a migration costs, which QEMU cannot show. No test moves a Deadline thread under the changed bound in particular.

**Deliberately not done**
- A sleeper as heavy as the spinners still moves them. The load is read at one instant (repair item 39 of `docs/repairs/261103/kernel-task-sched.md`), and a margin wide enough for that would be the old rule.
- A look asks only the busiest CPU of a domain, so the bound holds against that one (repair item 23 there).
- Two threads on a CPU of another node, with one idle here, stay: the threshold across nodes is three (repair item 24 there).

**How it was found**
From asking how far apart two busy CPUs may be, then running `pull_amount()` and `PullBudget` on the host over small splits of unequal weights.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does a move across a gap larger than the thread never get undone, and what about one across a gap exactly as large?
2. Why did equal threads start to move when the rule became "less than the gap", though no split of them alone changed?
3. Which two threads can still share a CPU while a lighter one has another to itself, and why was that accepted?
