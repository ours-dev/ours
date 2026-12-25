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

## A change of weight asks the run queue whether it holds the thread, not the thread's state (2026-12-24)

**Files**
- `kernel/kernel/task/scheduler_pi.cpp` — `Scheduler::Pi::common()` has one case in place of three
- `kernel/tests/block_weight_test.cpp` — new: `BlockWeight.*`
- `kernel/tests/scheduler_test_access.hpp` — `load()`, the count and the weight of a CPU in one hold of its lock

**Symptom**
A CPU with nothing on its queue counted a weight that was not zero, for the rest of the boot, and the balancer goes by that weight. It takes a change of a thread's weight between the moment the thread is Dead and its last switch. Nothing outside the tests makes one today.

**Cause**
A thread goes to sleep, or dies, in two steps: it writes its state under its PI lock, then it leaves its run queue under the queue's lock. `Pi::common()` read the state and took the second step for done. A thread of weight 1 whose weight became 3 in between was taken off with 3 where it had been put on with 1, and the queue's total was 2 short from then on. A block is not hit, because it holds its PI lock from the first step to the last and the change waits for that lock. `exit()` lets the lock go in between. The rule was right by the grace of a lock that says nothing about run queues, and it stood in the way of a block that lets go of its PI lock early (`.agents/tasks/sched-block-unlocked/DESIGN.md`).

**Change**
Before, `is_state_parked()` answered for a thread with no run queue lock taken, `!is_state_runnable()` for one asleep, and `is_state_ready() && !is_active()` for the idle thread. Now the lock of the thread's run queue is taken for every thread, and `runqueue_state().is_active()` is the one question: taken off, changed and put back if it is there, changed alone if not. A thread in a wait queue is given its new place there after that, beside the run queue and not in place of it. A reschedule is asked for a runnable thread only. Rejected: to wait until the thread is off its CPU and go on reading its state, which is one line and wrong with `sched_delay_dequeue`, where a sleeper stays queued after that.

**Reference**
Linux `rt_mutex_setprio()` takes `__task_rq_lock()` and then changes the task inside `sched_change_begin()` and `sched_change_end()`, which ask `task_on_rq_queued()` whether to take it off and put it back (`kernel/sched/core.c`).

**Verification**
The three tests failed before the change under both disciplines, the exit at its first of fifty threads, and pass after. `./ours test` on both, every kernel test on one and eight CPUs and on the four-node machine, and three rounds of the inheritance, override and mutex stress tests: one failure, `Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity` on eight CPUs under round-robin (`took 0 of 3`). It is put down to repair item 23 and not to this change: with a short thread waking on the third CPU, the round fails with the old `Pi::common()` (12 of 50) as with the new (17 of 50). clang-tidy reports nothing on the changed lines. The model of the design fails with the old rule and passes with this one. Not measured: a weight change of a parked thread now takes one run queue lock more, for each parked thread of the chain.

**Deliberately not done**
`exit()` still takes its PI lock a second time, for the scheduler to let go of. The faults of `sched_delay_dequeue` that the review found are in repair item 17.

**How it was found**
By going through everyone who holds a thread's PI lock and sees it asleep, for the design of a block that lets go of the lock early, and asking what each takes for granted. The model then showed the same fault for an exit in the code as it was, and a test that changes the weight of an exiting thread over and over hit it at once.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does a total that is wrong once never come right again?
2. Why did a block not show this fault, while an exit did?
3. Why is a thread that has just parked in a wait queue and on a run queue at the same time?

## The scheduler's comments say what the code does today (2026-12-24)

**Files**
- 9 sources of `kernel/kernel/task` and 15 headers of `kernel/include/ours/task` -- comments only
- `docs/api/kernel/include/ours/task` -- regenerated; six of the headers had no document

**Symptom**
113 comments were false, named something that is gone, stood above the wrong function, or told what the code did before. The one above `num_runnable()` described a lookup that was deleted and broke off in mid-sentence.

**Cause**
The steps that reshaped the scheduler changed functions and left the comments beside them, and comments written as the story of a fix have nothing that keeps them true.

**Change**
Each says what holds today, or is gone. A reason that still holds was kept, in the body beside its line where it is one. Two comments that stood on a definition, with none on the declaration, moved to it.

**Reference**
`.agents/skills/language/modern-cpp-development/references/comments.md`.

**Verification**
With the comments taken out, all 24 files are the same text as before. Every new comment was read against the code by two readers in turn, who tried to prove it false: 25 objections in the first round and two in the second, all taken. The second round also read the 377 comments that had not changed and found nine more; the wording of these and of the last two was not read a second time. `gen_api_docs.py`, the format check and the comment checks report nothing. `./ours test` on both disciplines and every kernel test on the four-node machine pass.

**Deliberately not done**
The comments of `fair.cpp` and `fair.hpp` were not checked: the files are the author's. No code was changed where a comment turned out to describe something the code does not do, and the comment now says so: `EnqueueOptions::Simulate`, `Front` and `ThisCpu` and `DequeueOptions::Simulate` are read by no discipline, `DequeueOptions::Migrating` and `Delayed` are passed by no caller, `on_thread_tick()` and `on_thread_dead()` are called by nobody, `Feature::HpTick` does not follow `SCHED_HPTICK`, a timeslice extension does not end by itself, and a discipline is told twice of an idle thread.

**How it was found**
A review of the scheduler's classes met comments that sat above the wrong function, and a sweep of every comment in the subsystem followed.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does a comment that tells the history of a fix go stale sooner than one that gives the reason?
2. Why may `num_runnable()` be trusted under the CPU's run queue lock, and not without it?
3. Why does a thread pinned to a CPU that is going offline still get queued there?

## A thread already enqueued is neither given a new profile nor enqueued again (2026-12-24)

**Files**
- `scheduler_state.hpp` — `SchedulerState::recompute_profile()` asserts, and its comment states the precondition
- `scheduler.cpp` — `Scheduler::enqueue_thread()` asserts
- `docs/repairs/261103/kernel-task-sched.md` — item 17

**Symptom**
None. Both rules were kept by the callers alone.

**Cause**
A run queue's count and weight are added at enqueue and taken off at dequeue, by the thread's weight then. A second enqueue counts a thread twice, and a profile worked out while it is enqueued leaves the total off by the difference. `dequeue_thread()` asserted its half; the other two had a comment or nothing.

**Change**
Both assert `!is_active()`, so release images carry neither check.

**Reference**
The assertion `Scheduler::dequeue_thread()` has had.

**Verification**
Each assertion was made to fail on purpose, by one added line in `Pi::common()` run under Fair with `BlockWeight.*`: a second `recompute_profile()` before the dequeue, and a second `enqueue_thread()` after the first. Each panicked with its message, and the lines were removed. With them in, `./ours test` passes on both disciplines and every kernel test passes on the four-node machine; clang-tidy reports nothing on the changed lines.

**Deliberately not done**
No test keeps either assertion honest: a test that trips one ends the machine. With `sched_delay_dequeue` on, the wake of a delayed sleeper would trip the second, which is item 17 (b); that build does not boot with or without this change.

**How it was found**
A review of the scheduler's classes: the rule of `recompute_profile()` was only a comment.

**The user's prediction**
None

**Three questions you should be able to answer**
1. The running thread is in no queue. Why is it still enqueued, and why must `Pi::common()` dequeue it before a new profile?
2. Why does `Pi::common()` dequeue with `Save` before it works the profile out?
3. Why would a delayed dequeue break the second assertion but not the first?

## Every block goes through park_thread() (2026-12-24)

**Files**
- `scheduler.hpp` — `Scheduler::Mode::Block`; the contracts of `park_thread()` and `reschedule()`
- `scheduler.cpp` — `reschedule_common()` asserts that the state and the mode agree
- `thread.cpp` — `do_suspend()` and `exit()` call `park_thread()`
- `.agents/tasks/sched-block-unlocked/DESIGN.md` — the contract to block names `park_thread()` alone

**Symptom**
None. A block had two ways in: a wait queue and a sleep called `park_thread()`, a suspend and an exit called `reschedule()`.

**Cause**
`reschedule_common()` works out from the thread's state that it is blocking, so either entry did the same, and no one place could say what a block requires.

**Change**
`park_thread()` is the entry for a thread that has stopped, whatever stopped it, and says so with `Mode::Block`. The other five entries are for a thread that stays runnable. One assertion holds them to it. `Mode::Block` picks as `Mode::Regular` does.

**Reference**
None looked up.

**Verification**
With the assertion in and the two callers as they were, the dbg image panicked on the first thread to exit (`thread laborer is blocking and came in as if not`). With them changed, `./ours test` passes on both disciplines and every kernel test passes on the four-node machine; clang-tidy reports nothing on the changed lines.

**Deliberately not done**
The PI lock is still held into the scheduler. Letting it go is step 3 of `sched-block-unlocked` proper: it needs step 2 there (`park()`), and the decision on when a blocking thread lets the lock go.

**How it was found**
A review of the scheduler's classes.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Which states does a thread write before `park_thread()`, and which of them is never woken?
2. Why could `exit()` not call `Thread::Current::reschedule()`?
3. What would the assertion catch if a thread were preempted after it wrote itself Parked?

## The pick and the preemption check rank disciplines the same way (2026-12-24)

**Files**
- `scheduler_profiles.hpp` — `outranks()`, `DISCIPLINES_BY_RANK` and a compile-time check of the two
- `scheduler.cpp` — `pick_next_thread()` walks the table and has no shortcut past it; `preempt_if_needed()` asks `outranks()`
- `schedule.hpp` — what `evaluate_next_thread()` of a higher discipline has to answer
- `scheduler.hpp` — `pick_next_thread()` says in what order it asks

**Symptom**
None yet. A woken Deadline thread would have preempted a Normal one, and the pick that followed could have taken a Normal one.

**Cause**
`preempt_if_needed()` took a later enumerator to outrank an earlier one, which is the settled rule. `pick_next_thread()` walked the enumerators from the first, and before that asked a running Normal thread's discipline alone when its count of queued threads equalled the run queue's. Under Fair the count drifts (repair item 10), so the equality can hold with a thread of another discipline waiting. Deadline has no implementation, so nothing ran into either.

**Change**
The rank is written once, as `outranks()`. The pick walks `DISCIPLINES_BY_RANK` and nothing else, and a static assertion holds that the table names every discipline, each outranking the next. The shortcut is gone rather than repaired: what it saved is one call that finds no schedule, and a check that no higher discipline has a thread would cost as much.

**Reference**
None looked up.

**Verification**
With the table in the order the pick used to walk, the build failed on the static assertion. So did a table of `{Count, Deadline}`, which has the right length and leaves Normal out. With it corrected, `./ours test` passes on both disciplines and every kernel test passes on the four-node machine; clang-tidy reports nothing on the changed lines. No test can show the difference at run time until Deadline exists.

**Deliberately not done**
A thread nominated by a directed yield still wins the pick without a look at rank. That and the other places that take there to be one discipline are repair item 42. The cost of a reschedule without the shortcut was not measured.

**How it was found**
A review of the scheduler's classes.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why does the enum keep `Normal` first although `Deadline` outranks it?
2. What goes wrong if a discipline that ranks above another answers null while its thread runs?
3. What would a new discipline have to change for the build to pass?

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

## A block may come to the scheduler holding nothing (2026-12-24)

**Files**
- `wait_queue_base.hpp`, `wait_queue_base.cpp` — `park()`, and `park_queued()` for what it shares with the park that keeps its lock
- `concurrent/chain_lock_transaction.hpp` — `until_done_under()`, in the `system/lib/concurrent` repository
- `scheduler.cpp`, `scheduler.hpp` — `reschedule_common()` accepts a block with no transaction; `switch_context()` loses `holds_pi_lock` as a parameter and asks the lock
- `wait_queue_test.cpp`, `chain_lock_transaction_test.cpp` (the library's) — the tests

**Symptom**
None

**Cause**
A thread that blocks kept its PI lock into the scheduler: `reschedule_common()` asserted it, and `switch_context()` took a flag to let go of the lock before the switch and take it back after. Nothing needs it since `Pi::common()` asks the run queue (`.agents/tasks/sched-block-unlocked/DESIGN.md`).

**Change**
`WaitQueueBase::park()` runs an attempt that queues the thread, and parks once the attempt has let go of everything, with interrupts and preemption off from that unlock to the switch. `until_done_under()` is what keeps them off: a transaction under state the caller has saved (`system/lib/concurrent`, a repository of its own). The scheduler accepts a block with no PI lock and no transaction, and `switch_context()` asks the lock whether there is one to let go of. Only the tests call `park()`: the waits move in the next step.

**Reference**
Linux: `__schedule()` takes the run queue lock alone, and `try_to_wake_up()` waits for `p->on_cpu`.

**Verification**
`WaitQueue.AWakeThatBeatsTheSwitchWaitsForIt` holds a thread between its unlock and its switch while another CPU wakes it. Before the scheduler change a park through `park()` panicked, "blocks without its PI lock". With the waker's wait for `on_cpu` taken out, the test fails on the thread being queued while a CPU runs it. The library's host test shows the saved state back between two attempts and still saved on return.

**Deliberately not done**
No wait uses `park()`. `holds_pi_lock`, `set_aside()` and `put_back()` stay for those that keep their lock. How long a block takes was not measured.

**How it was found**
Step 2 of the design.

**The user's prediction**
None

**Three questions you should be able to answer**
1. What would a wake raised on the blocking CPU do between the unlock and the switch, with interrupts on?
2. Why does the waker not write the thread's state as soon as it has the PI lock?
3. Why may `switch_context()` ask `is_held()` when another CPU may hold the same lock?

## No wait keeps its PI lock into the scheduler (2026-12-25)

**Files**
- `wait_queue_base.cpp`, `owned_wait_queue.cpp`, `rwlock.cpp`, `mutex.cpp` — each attempt ends once the thread is queued, and `park()` does the rest; `park_and_assign_owner_locked()` is `enqueue_and_assign_owner_locked()`
- `thread.cpp` — `sleep_etc()`, `do_suspend()` and `exit()` end their guard before `park_thread()`; `exit()` loses its second one
- `wait_queue_base.hpp` — `WaiterState::sleep()` is `prepare_sleep()`, which writes and does not park; `park_thread_postamble()` is gone, and `park_queued()` is the one function that parks a queued thread

**Symptom**
None

**Cause**
Every block took its PI lock into `reschedule_common()`, and `switch_context()` let it go and took it back. Step 2 made room for a block that holds nothing.

**Change**
Each wait writes its state under the PI lock, lets every lock go, and parks, with interrupts and preemption off from the unlock to the switch. What a waiter does after a wake runs with nothing held: `Mutex` reads its holder there.

**Reference**
Linux: `__schedule()` takes the run queue lock alone.

**Verification**
With `reschedule_common()` made to refuse a block that holds a PI lock or is in a transaction, the boot panicked at its first block before these changes. After them the kernel's tests pass under that assertion, but for the tests that park keeping the lock on purpose. The assertion itself is step 4's.

**Deliberately not done**
The switch still asks whether there is a lock to let go of, for the tests that park keeping it. The two timer handlers still only try the PI lock. How long a block takes was not measured.

**How it was found**
Step 3 of the design.

**The user's prediction**
None

**Three questions you should be able to answer**
1. A timeout is armed before `sleep_etc()` writes its state: why can it not fire in between?
2. Why may `exit()` take locks between its unlock and its park, when a waiter may not?
3. A waker finds a suspending thread after its unlock and before its switch: what does it wait for?

## No lock and no transaction crosses a context switch (2026-12-25)

**Files**
- `scheduler.cpp`, `scheduler.hpp` — `switch_context()` neither lets a PI lock go nor takes one back; `reschedule_common()` asserts that no transaction is active
- `kconcurrent/chain_lock_transaction.hpp` — `set_aside()` and `put_back()` are gone
- `chain_lock_transaction_test.cpp`, `block_weight_test.cpp` — their parks hold nothing; the reschedule inside a `Guard` is gone from the first

**Symptom**
None

**Cause**
Since the waits let go of their locks before parking, the only users of a switch that carried a PI lock and a transaction were tests.

**Change**
The mechanism goes, and the assertion that replaces it is for every switch, not only a block: every chain lock is held in a transaction, so no transaction is also no PI lock.

**Reference**
None looked up.

**Verification**
With the assertion alone, the test that rescheduled inside a `Guard` panicked. After the removal the kernel's tests pass under it on both disciplines.

**Deliberately not done**
The library keeps `restart()` and its reserved tokens, which its own tests cover. The timer handlers still only try the PI lock. How long a block takes was not measured.

**How it was found**
Step 4 of the design.

**The user's prediction**
None

**Three questions you should be able to answer**
1. Why is "no transaction is active" enough to say that no PI lock goes into the switch?
2. Why may a preemption be asserted to be outside any transaction?
3. What would a new wait have to do to park, and what would tell it that it kept a lock?
