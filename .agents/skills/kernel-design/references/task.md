# Tasks, scheduling, locking, time

## Scheduler

- The scheduler and its types live directly in `ours::task` (the user's
  layout choice, 2026-11-07). Headers and sources sit in the task
  directories, and GN builds the scheduler as `//kernel/kernel/task:scheduler`.
- Fair (`kernel/kernel/task/fair.cpp` and `kernel/include/ours/task/fair.hpp`)
  is the user's own design and the sole `Discipline::Normal` implementation
  (the bring-up round-robin discipline and `sched_normal_discipline` switch
  were removed on 2026-12-24). Do not edit Fair at all. A
  refactor whose value depends on changing `fair.cpp` must be put to the
  user. In the generic scheduler machinery (`scheduler.cpp`), ask before any
  fix beyond a plain seeding or ordering defect.
- The framework around the algorithm may be restructured boldly; what the user
  protects is the scheduling algorithm, not the size of a change.
- `ours/task/scheduler.hpp` declares the scheduler's interface and its own
  operations, private ones included, and no adapter (the user's line,
  2026-12-30). An adapter only hands out a field, answers a bookkeeping
  question, asserts, or wraps a lock or a walk. It goes in `Scheduler::Impl`
  (`kernel/kernel/task/scheduler_impl.hpp`) when more than one source calls it,
  in `Scheduler::Local` (`scheduler.cpp`) otherwise, or, when it only reads a
  thread, in a namespace of its `.cpp`, taking `Thread const &`. Friendship
  never reaches a namespace, which is why the nested classes exist. Moving
  every private function no outside code calls was tried and reverted: it took
  `enqueue_thread()`, `put_prev_thread()` and the other operations out of the
  class.
- The scheduler is a fixed two-level tree (the user's design, 2026-12-25):
  `Scheduler` is the root of a CPU, owning its run queue lock (`m_rqlock`),
  monotonic queue clock (`m_clock`), running/idle thread slots, topology roots
  (`sched_domain()`, `llc_domain()`), and two-lock migration transport
  (`ISchedule::Puller`), and each discipline has a stateful child implementing
  the virtual `ISchedule` interface (`kernel/include/ours/task/schedule.hpp`)
  that directly owns its own discipline run queue (`FairScheduler` in `fair.*`,
  owning `FairRunQueue`, its directed-yield nominee `m_nominated`, atomic
  `m_load` and `m_num_runnable`, and `m_next_balance`). There is no composite
  `RunQueue`, `CpuSlot`, or `Scheduler::Balancer`, and root `Scheduler` does
  not mention `Weight`. Every queue mutation runs under outer `Scheduler`'s
  `m_rqlock`; `ISchedule` children never acquire locks or send IPIs. One
  discipline outranks another if its enumerator is later (`Deadline` over
  `Normal`), and `pick_thread()`, `arm_preemption_deadline()` (via unified
  `next_event()`), and `balance()` consult disciplines in
  `DISCIPLINES_BY_RANK` order. Design: `docs/design/261225/ischedule.md`.
- `Discipline::Deadline` is implemented by `DeadlineScheduler`
  (`kernel/include/ours/task/deadline.hpp`, `kernel/kernel/task/deadline.cpp`,
  the user's choices of 2026-12-25): Zircon-style non-throttling CBS/EDF using
  `Utilization = ffl::Fixed<i64, 30>`, `DeadlineParams`, and
  `DeadlineDynamicState` (`start_time`, `finish_time`, `time_slice_ns`), with
  $O(1)$ multi-period rollover on slice exhaustion (`advance_exhausted`), CBS
  wakeup anti-amplification (`activate_wakeup`), single-period bounded
  `yield_thread()` (`forfeit_slice`), and outer-locked `PullBudget<Utilization>`
  balancing across `SchedDomain`s. `WaiterState::QueueKey` ranks waiters by
  `(Discipline, finish, seq)` so `Deadline` waiters wake ahead of `Normal` in
  EDF order without dividing by `Weight{0}`. Dynamic CBS lag
  ($L = s - (f - t) \cdot U$) and urgent `finish_time` are conserved at PI graph
  sinks (unlinked/runnable/plain-queue `Thread`s and unowned `OwnedWaitQueue`s)
  across `Scheduler::thread_base_profile_changed()`,
  `upstream_thread_base_profile_changed()`, `join_node_to_pi_graph()`, and
  `split_node_from_pi_graph()`, while `Normal <-> Deadline` PI transitions
  compose directly with untouched `FairScheduler` `Save`/`Restore` and
  `debt_aside`. Design: `docs/design/261225/deadline-pi.md`.
- A thread that comes to a busy CPU makes it pick again under Fair, rather than
  being weighed first: the pick is how the CPU sets its deadline for the new
  waiter, and a count found next to no arrival that changed neither
  (2026-12-23).
- A CPU that stays busy balances from a preemption, rate-limited: there is no
  tick to do it from, and a pull at the pick was decided against on 2026-11-05.
- Busy CPUs are evened out to a quarter over one thread, whatever the threads
  weigh (the user's call of 2026-12-30): a move needs a gap of at least 1.25
  times the thread's weight (`PullBudget::fits_the_gap()`). A gap of just over
  the weight let light background threads move equal ones to and fro. Two
  threads one priority above a third may still share a CPU beside it.
- A pick of the running thread leaves it where it is: neither
  `put_prev_thread()` nor `set_next_thread()` runs, except after a yield, and a
  discipline renews a spent slice in `update_thread()` (2026-12-23; not a change
  to each discipline's `set_next_thread()`, which would have meant editing
  `fair.cpp`).
- Cross-CPU placement and balancing split policy from locking along Linux's
  `struct sched_class` boundary while keeping all locks in outer `Scheduler`
  (the user's call of 2026-12-25): each `ISchedule` child decides target CPU
  placement (`select_thread_cpu()`), wakeup/affinity peer kicks
  (`on_thread_unpark()`, `on_thread_affinity_changed()`), and domain imbalance
  (`balance(BalanceMode, Puller &)`), whereas outer `Scheduler` owns
  `Scheduler::balance()` and `ISchedule::Puller::pull_from()`, which acquires
  `victim.m_rqlock`, filters ready off-stack affinity-compatible waiters,
  detaches the batch (`Placement::Migrating`), drops `victim.m_rqlock`, takes
  `thief.m_rqlock` (or routes via `finish_migration()` if `thief` deactivated),
  and sends IPIs. Idle balancing runs from `IdlePowerThread::loop()`
  (`scheduler.balance(BalanceMode::Idle)`) before halting and is also callable
  remotely for any thief CPU with a restricted victim mask; periodic balancing
  runs from `Scheduler::preempt()` (`BalanceMode::Periodic`). Each CPU's
  hierarchical topology (`SchedDomain` bottom-up `parent`/`child` chain with
  owner-inclusive `span` and a shared circular `SchedGroup` ring per
  `DomainLevel::{Smt, Llc, Package, Numa}`) lives in pure
  `kernel/lib/sched_domain`, built once from `mm::CpuNodeMap` in
  `kernel/kernel/task/scheduler_domains.cpp` and attached to `Scheduler` as
  `sched_domain()` and `llc_domain()`. Work-stealing knobs (`task::Knob`,
  `task::StealPolicy`, `kernel.sched.steal.<name>`, `steal.policy`) and batch
  sizing (`task::pull_amount()`, `task::PullBudget<Weight>`) live in
  `ours::task` (`steal_budget.hpp`, `steal_policy.hpp`), decoupled from
  `kernel/lib/sched_domain`.
- A woken thread is placed from the CPU it was last on (the user's call of
  2026-12-24; not the waker's, which crowds busy wakers and interrupt CPUs, and
  which Zircon takes only for a synchronous wake): that CPU if idle, else the
  first idle CPU of its tiers, else the fewest threads, with another node only
  for two fewer. The discipline's preference is still asked first.
- Numerics follow Zircon: weights and times are `ffl::Fixed`
  (`SchedWeight` is `ffl::Fixed<int64_t, 10>`, a fraction in (0, 1]). No Linux
  integer weights, no `wmult` reciprocal table. Read
  `zircon/kernel/include/kernel/scheduler_state.h` before designing any
  scheduler primitive.

## Thread and wait-queue locking

- `Thread` keeps `WaiterState` for waiting and `SchedulerState` for
  scheduling (the user's naming choice, 2026-11-07). Use
  `ours/task/scheduler_state.hpp` and `Thread::scheduler_state()` in the
  framework.
- `WaitQueue` and `OwnedWaitQueue` directly inherit `WaitQueueBase` (the
  user's layout choice, 2026-11-12). The base owns waiter storage and
  targeted wake operations, so `WaiterState` records a `WaitQueueBase *`.
  Concrete queues supply their own notification and ownership operations.
- Never propose a global thread lock. `Thread` (`m_pi_lock`,
  `m_resource_lock`), `WaitQueueBase` (`m_lock`) and each per-CPU run queue
  (`rqlock`) lock separately. What is missing is the protocol for taking an
  arbitrary priority-inheritance chain of those locks: Zircon's ChainLock
  (`zircon/system/ulib/concurrent/include/lib/concurrent/chainlock.h`, design in
  `zircon/kernel/lib/kconcurrent/docs/chainlock.md`). The
  `OwnedWaitQueue::lock_pi_chain_*` stubs are reserved for it, and the empty
  `system/lib/concurrent` exists to hold it.
- A CPU's request to pick a thread again is the CPU's (`RescheduleRequest`), not
  the running thread's; `PreemptionState` holds only what keeps preemption off
  (T-0071, 2026-12-31). A wake goes through `WaitQueue::notify_one_with()` or
  `notify_all_with()`, which own the order of locks and carry the request out
  before they return. So whoever wakes under a spin lock, or allocates or frees
  frames under one, takes it `IrqSaveAndPreemptDisable`;
  `WaitQueue::assert_may_notify()` checks it.
- A chain lock is taken and released only in the transaction active on the CPU
  (`kconcurrent::ChainLockTransaction`), which gives it its token and counts
  it, after Zircon (the user's decision of 2026-12-22, over call sites that pass
  a token: a `Guard`'s lock was then accounted nowhere). Transactions do not
  nest, so a second lock is never waited for without a way to give way; a
  `Guard` is a transaction of its own lock. A call site writes one attempt for
  `until_done()`, which owns the retry. No transaction crosses a switch: a
  thread that blocks ends its attempt first and then parks
  (`WaitQueueBase::park()`), and `reschedule_common()` asserts that none is
  active (2026-12-25, over taking the transaction off the CPU and back with
  `set_aside()` and `put_back()`: nothing needed the PI lock held to the
  switch, and each block paid a second acquisition of it). Tests stand in for a
  second holder through `concurrent::ChainLockTestAccess`, the only other draw
  of a token. The design is
  `docs/design/261222/chain-lock-transaction.md`.
- `m_pi_lock` is a `ChainLock` (`ours/sync/chain_lock.hpp`, the
  user's decision of 2026-12-15, "follow Zircon with ChainLock"), wrapped in
  lockdep as before. A site that takes it with nothing else held uses the
  ordinary `Guard`, which is a transaction of that one lock: it waits and
  never backs off. A walk along a chain
  (`OwnedWaitQueue::lock_pi_chain_common()`) takes the locks in the caller's
  transaction (`acquire_in_chain()`) and backs off for an older one. A wait
  queue's lock (`WaitQueueBase::m_lock`) is a `ChainLock` too, since a
  lock that cannot say "back off" deadlocks a walk (the user's decision of
  2026-12-15). The walk's locks bypass lockdep, which reports same-class
  nesting as a cycle; the token order is what rules a cycle out. No site may
  hold a PI lock and then wait for an owned queue's lock without giving way,
  because an older walk that holds the queue and waits for that PI lock
  deadlocks with it; the parks, the wakes and the `Mutex` slow paths take
  their locks in one transaction and give way, as does `disown_all_queues()`.
  A plain `WaitQueue` (`Event`, `Semaphore`) ends every chain, so its sites
  are safe. `RwLock` waits in one owned queue whose owner is the writer that
  holds it, and hands the lock over before every wake: a woken writer left to
  compete for it has no owner to boost until it has run, and could be
  overtaken (the user's decision of 2026-12-23, `Mutex`'s choice against
  convoys notwithstanding). A writer's release wakes every waiting reader, not
  only those ahead of the first writer as Zircon's `BrwLockPi` does, which was
  predicted to cost a third of a mixed load's reads.
  The wake of one parked thread (`handle_timeout()`,
  `suspend_or_kill()`, through `try_unpark_thread()`) walks from the thread in
  the transaction that holds its PI lock: the queue, then for an owned queue
  the owner's chain, waiting for a younger holder; false means an older one
  held a lock on the way, and the caller lets go of the PI lock and begins
  again from looking at the thread. A cycle in the chain is refused or stopped
  at, as the caller asks (`LockingBehavior`), and the walk says whether it
  took the node the loop closes on itself or it is the caller's
  (`PiChainLock::walk_took_cycle_node`, `stop_point()`), which decides who
  lets go of it. A thread's blocking queue is set under the thread's PI lock
  and the queue's. Every wake of an owned queue clears it with both held too,
  but a plain queue's notify clears it under the queue's alone, so the walk
  reads it again once it holds the queue, and a thread gone from it ends the
  chain (the user's choice of 2026-12-16, over taking the PI lock before the
  dequeue).
- Parking with an owner (`park_and_assign_owner(curr, new_owner, ...)` and
  its two halves, `lock_for_park_and_assign_owner_or_backoff()`/`_locked()`
  then `park_and_assign_owner_locked()` or
  `cancel_park_and_assign_owner_locked()`) is one transaction, its token kept
  across retries: the parking thread's PI lock first
  (`ChainLock::acquire_first_in_chain()`), then the queue's, then the new
  owner's chain, then the old owner's as far as it meets the new one or the
  parking thread (`lock_for_owner_replacement()`); on back-off everything goes
  and it begins again. The old owner's chain is taken without waiting for
  anybody (`Waiting::Never`): a transaction may wait for a younger holder only
  while what it holds is no lock a site that never gives way waits for, and
  the end of the first chain can be one (a plain queue a thread is
  entering), which a single walk only ever takes last. PI lock before queue is a
  departure from Zircon, which takes the queue first: it is the direction a walk
  goes, so every site that cannot back off keeps one order (the user's choice of
  2026-12-16). The old owner goes before the thread is enqueued and its edge
  added, then the new owner. An owner that would close a loop is left out for a
  park, which never fails for it, and is `Status::BadState` for `assign_owner()`
  (the user's choice). `release()` takes no token and is checked by CPU. The
  lock counts as a spin lock held (`spinlock::priv::note_lock_taken()`), which
  the page-fault path reads.
- Inherited weight is a sum (`effective = base + inherited`, the user's
  decision): an owned queue's `m_ipv` is the sum of its waiters' effective
  weights, and a thread's `inherited` is the sum of `m_ipv` over the queues
  it owns. Adding or removing an edge therefore changes the node after it by
  one number, the same number at every node down the chain
  (`OwnedWaitQueue::begin_propagate()`, `complete_propagate()`), written with
  the whole chain held and handed, at each thread, to one of the scheduler's
  four entries by the operation (`Scheduler::join_node_to_pi_graph()`,
  `split_node_from_pi_graph()`, `upstream_thread_base_profile_changed()`;
  `thread_base_profile_changed()` for a thread's own base), which share
  `Scheduler::Pi::common()` and re-place the thread in its run queue if it is
  in one. Whether it is, the queue says under its lock, and not the thread's
  state: a thread says that it is asleep or Dead before it leaves its queue, and
  one taken to be off it by then left the queue's total wrong for good
  (2026-12-24, as Linux `task_on_rq_queued()`). Each
  waiter keeps a record of what it has added to its queue
  (`WaiterState::pi_contribution()`, zero when it has added nothing), and
  removing the edge takes the record back and not the thread's weight now,
  because the record is what every propagation through the waiter kept in step
  with the queue. A loop in the chain is written once round and the node the
  edge starts at not at all. The debug build checks every node written against
  the sum of its inputs. The park with an owner adds a waiter's edge, and every
  wake of an owned queue takes it back with the waiter's PI lock, the queue's
  and the owner's chain held, before the queue's lock goes
  (`OwnedWaitQueue::wake_threads_locked()`,
  `WaitQueueBase::try_unpark_thread()`); a plain queue's wake writes nothing of
  a chain. A change of weight asks the thread's discipline whether its CPU
  should reschedule (`profile_changed_preempt`, called by
  `Scheduler::Pi::common()` under the run queue lock), and a
  discipline with no answer of its own gets no reschedule (the user's two
  decisions of 2026-12-16, after Linux `prio_changed_fair()`, which asks the
  class through `wakeup_preempt()`, where Zircon's `Scheduler::Pi::Common()`
  reschedules every runnable target and its pick weighs the current thread). The
  caller does not work the answer out from the weights, because what a weight
  means to the order of a queue and what a reschedule does to the running thread
  are the discipline's to know. Fair's pick weighs the running
  thread since 2026-12-22, which keeps the CPU while it is owed service and no
  waiter that is owed any has an earlier deadline. Fair answers by the pick it
  would make now, for a waiting
  thread that got heavier and for the running one when it got lighter
  (`Fair::profile_changed_preempt()`); not for the running thread that got
  heavier, since a pick in the middle of its request could name another and take
  the CPU from the owner of a lock as it is hurried on. After a no the change
  waits for the CPU's next reschedule for another reason. The clock of the run
  queue is brought up to now before the change (`Scheduler::Pi::common()`): it
  stands at the CPU's last scheduling event, and time run before the change is
  charged at the old weight. As for a wakeup
  (`Scheduler::unpark_preempt()`), a CPU running its idle thread is always sent
  one, and a thread of another discipline is ranked by discipline.
- Under Fair the owner of a contended lock runs first and pays later (the user's
  decision of 2026-12-22). While it inherits weight, what it owes is set aside
  and it is placed as owing nothing, as its waiters would otherwise wait for a
  debt that is not theirs; the first placement after the last of them is gone
  asks for it again (`Fair::take_owed()`). A thread alone on its CPU can owe
  nothing, and a release takes the weight back before it queues the waiter, so
  the debt stays aside until another thread is queued there
  (`Fair::collect_debt()`).
- Every thread's time slice is `scheduling_period()`, 8 ms, whatever its weight
  and however many share the CPU (the user's decision of 2026-12-22; it was
  64 ms by a wrong constant until then). Two things follow it: a request and
  the lag limit of two of them under Fair, and how far the
  key of the next item can move a waiter. A test that times turns gives its
  threads a longer slice (`SchedulerTestAccess::set_slice()`) and does not rest
  on the period.
- A wait queue wakes its waiters in the order of a key in a unit every
  discipline shares: the time a thread parked plus a virtual period at its
  weight (`WaiterState::QueueKey`, `to_virtual_time()`), so no discipline
  implements it. A changed weight, an override or an inherited one, re-keys a
  parked waiter from the time it parked and the new weight
  (`WaitQueueBase::requeue_waiter_locked()`, from `Scheduler::Pi::common()`,
  under the queue's lock the PI chain holds). The move is bounded, about 21
  periods at most, where an order by weight alone could starve a light waiter
  (the user's choice of 2026-12-18, after Linux `rt_mutex`, whose key is a
  priority every scheduling class maps to, and Zircon, whose key is a stored
  `finish_time` that a fair thread's weight does not move).
- `Mutex` takes part in priority inheritance through its `OwnedWaitQueue`. A
  contended acquire is one transaction: its PI lock
  (`acquire_first_in_chain()`), the queue's, Contended set in the state word
  under that lock, then `lock_for_park_and_assign_owner_locked()` naming the
  holder the state word names; Contended is set before the owner's chain is
  taken because it keeps the owner the owner, and alive, until it takes the
  queue's lock, and a contender that backs off leaves it set. A contended
  release is the other: the queue's lock, the old owner's chain from it (the
  releasing thread), the front waiter's PI lock
  (`lock_for_wake_operation_locked()`), waited for only when the queue has no
  owner or its owner is the running thread, since only then does the held chain
  hold no thread a CPU may be switching to; then the new state is published, and
  `wake_threads_locked(AssignOwner)` moves the queue's edge from the old owner
  to the woken thread, takes the woken thread's edge back and wakes it under its
  PI lock, and the queue's lock goes last. Zircon's order (the user's decision
  of 2026-12-16); a wake that assigns the owner wakes one thread. A thread woken
  this way may release the mutex by the fast path and free it before the release
  has let go of the queue's lock, so `~Mutex()` waits until that lock is free,
  as Zircon's does.
- A context switch takes and carries no PI lock. A thread's `on_cpu`, set by the
  pick and cleared once the switch away from it is over, keeps its stack to one
  CPU: a wake, a mover and a reaper wait for it, a steal passes it by, and a
  CPU takes no lock between unlocking its run queue and clearing it, so anyone
  may wait with any lock held. A preemption takes the run queue lock alone, and
  so does a block: it writes why under its PI lock, lets every lock go, and has
  interrupts off from that unlock to the switch (revised 2026-12-25 from the PI
  lock held to the switch). This is Linux's
  `p->on_cpu`, not Zircon's chain-lock hand-off (2026-12-23, model in
  `.agents/tasks/sched-core/model.py`): the hand-off put a PI lock on every
  preemption and a lock-order inversion into the pick.
- The two timeout handlers (`handle_timeout()` and the one `sleep_etc()` arms)
  only try the thread's PI lock (`Timer::trylock_or_cancel()`), so that a
  thread woken by someone else, spinning in `Timer::cancel()`, never waits for
  whoever holds its lock: a chain walk through it has no length limit, and the
  wait queue path cancels with interrupts off. Not for a deadlock: no thread
  holds a chain lock when it cancels, so a plain lock would be safe and a few
  lines shorter (the user's decision of 2026-12-25).
- `Thread`'s two locks follow Linux's `task_struct`, not Zircon:
  `m_pi_lock` is `p->pi_lock` (PI edges, state transitions, wakeup
  serialisation; nests outside the run-queue lock), and `m_resource_lock` is
  `alloc_lock`/`task_lock()` (the resources a thread holds; never on a
  scheduler path).

## Thread lifetime and reaping

Kernel threads keep Zircon's shape: `Thread::spawn()` returns a raw
`Thread *`, and exactly one party frees a thread -- the thread itself when
Detached, through a Dpc on its stack, or its one joiner (`Flags::Joined`). The
design is `.agents/tasks/thread-join/DESIGN.md`.

An exiting thread tells whoever frees it from its own `exit()`, while it is
still on its stack: it signals its joiner, or, if Detached, queues the Dpc that
frees it, which is on the stack it frees. Whoever frees a thread waits for
`on_cpu()` to clear first, in `destroy()`, so the switch knows nothing of exits
or joins (the user's decision, 2027-01-01, which replaces telling the joiner
from the switch, 2026-12-31). `exited()` therefore means Dead, not off its
stack. `join()` needs no Dpc worker, and the workers themselves are joined.
Counting references was weighed again and not taken: the thread's own reference
would still have to be dropped after the switch, by the scheduler or a Dpc. A
Dpc whose callback frees it or enqueues it again calls `DpcRunner::release()`
first.

Every thread ends in its own `exit()`. `kill()` starts one that was never
started, and the trampoline meets the signal ahead of the entry (the user's
decision, 2027-01-02); a `suspend()` ahead of the start does not start it, and
parks it before its entry once it is. An exit goes through
Dying, where no wait queue can be given to the thread any more, takes back
those it owns, and only then is Dead (2026-12-31,
`.agents/tasks/archive/2612/thread-life/DESIGN.md`).

The task layer names nothing of the object layer. It knows a user thread by
its `task::UserThreadCallbacks`, and keeps a pointer for a layer above in a
`ThreadSlot` that the kept type names. The implementation is a member of
`ThreadDispatcher`, not its base: a dispatcher has no vtable.

The boot thread ends with the boot: `Thread::Current::become_idle()` switches
to the boot CPU's idle thread, on that thread's own guarded stack.

Tried and abandoned, the user's call of 2026-10-10
(`.agents/tasks/thread-handle/DESIGN.md`): a move-only `JoinHandle` from
`spawn()`, an `UnstartedThread` typestate in front of it, and freeing by the
last of two references (the handle's and the thread's own). It worked and
passed every test, and was reverted because it added kernel code for an
interface only kernel threads use; user threads reach the kernel through
`ThreadDispatcher` and object handles. Ownership semantics -- RAII handles,
join-on-drop or detach-on-drop -- belong in a user-space thread library built
on thread handles, the way libc's `thrd_join()` and Rust's `JoinHandle` sit
on top of Zircon's. Do not propose them for kernel threads again without a
new reason; what the kernel owes such a library is a thread handle and a
waitable "terminated" signal on it.

## Posting a port from interrupt context

The accepted design's rule that an interrupt-context producer only queues a
Dpc (`docs/design/260923/userspace-interface.md` 4.8, hard rule 3) has one
exception, the user's call of 2026-10-04 (D6 (a1) in
`.agents/tasks/archive/2610/microkernel-interrupts/DESIGN.md`): an interrupt
object queues its packet on its bound port straight from the handler, as
Zircon's `InterruptDispatcher::InterruptHandler()` does. The reason: that work
is bounded and allocates nothing. The packet is embedded in the interrupt
object, queued under the port's interrupt-queue spin lock (L3), and the waiter
is woken through the port's counting `sync::Semaphore`, whose `post()` takes
only spin locks with interrupts off. A Dpc would add a thread switch per
interrupt and make destroy cancel it first, capping the latency later. The lock
order on that path is L1 (line) -> L2 (interrupt object) -> {LI (IO-APIC), L3};
L3 is never held with the port's Mutex. Any other interrupt-context producer
still goes through a Dpc.

## Interrupt lines: owned domains and explicit controller contracts

The line owns masking and deferred holding: the deliberate genirq-derived
exception chosen on 2026-10-05. The accepted 2026-11-03 rewrite is specified in
`docs/design/261103/irq-redesign.md`. The user selected object model B,
suspended learning exercises and retained the HIrqNum/VIrqNum spelling. The
reference kernels identify useful roles; they do not prescribe our object
shape or synchronization protocol.

- Public Registration owns immutable callbacks/context/RegistrationOptions;
  the caller retains its stable address through detach and drains its own
  completion calls before reuse or destruction. Only Line invokes callbacks.
  Shared, Permanent and Oneshot combinations and unknown bits are validated
  before occupancy or hardware changes. Permanent never shares or detaches.
- Line, Domain and DomainRegistry are private. Line owns mutable occupancy,
  Held/Dying and cached trigger under L1. Domain owns transactional maps and
  boxed Lines. The directory owns domains and coordinates publication,
  revocation, IRQ RCU grace and reclamation. No public storage pointer escapes.
- DomainEndpoint is the controller-owned entry. dispatch(source) holds its own
  IRQ RCU reader scope over lookup and flow. Some means the source was found
  and completed, even if unclaimed; None leaves unmatched EOI to the root.
  Controllers stop delivery before removal and retain ops/context through it.
- HIrqNum and VIrqNum are separate scoped u32 types, with no implicit numeric
  or cross-conversion. The user retained these names; do not reintroduce
  primitive aliases. irq_for_source(domain, source) always names its domain;
  source_for_irq(id) recovers the local source. Syscall wire values remain
  u32 and convert at the ABI boundary. Vectors are a third distinct type.
- Each domain assigns consecutive kernel ids from an aligned block above its
  local hardware range and the global allocation floor. Ids are never reused.
  Root is permanent; other domains can be revoked and removed. The directory
  keeps ownership through Removing and the reader grace period, then moves
  it out under its Guard and destroys outside the writer lock.
- Ordinary controls share with_line, a structural C++ operation that owns
  lookup, status propagation and the complete reader scope. There is no
  second public storage/control facade or virtual resolver hierarchy.
- Every dispatch uses the same real L1 Guard, Permanent included, with
  interrupts and preemption disabled. The 2026-11-03 guard requirement
  supersedes the earlier lockless Permanent path. Mutable line facts are
  TA_GUARDED and helpers TA_REQUIRES; no analysis escape is permitted.
  Statistics read outside L1 are atomic.
- L1 stays held across callbacks; detach taking it is the callback barrier.
  Orders are L1 -> LI for controller registers or L1 -> object L2 -> port/wait
  internals. Owners release L2 before line control. No callback controls any
  line: two line locks have no order. Named runtime lockdep classes still
  depend on unfinished library infrastructure; do not bypass its Guard.
- Held records deferred line work, while owner debt stays under its own L2.
  Completion takes L1, validates attachment and calls bounded readiness under
  L2 before clearing Held/unmasking. Physical owner readiness is Idle/Waiting,
  not Triggered/NeedAck/Destroyed. This prevents an old ack reopening newer
  work without tokens or duplicate debt. Ack/wait drop L2 before completion.
- A level Oneshot line masks before notification and remains masked on
  WakeThread; unmask leaves Held intact. Edge delivery coalesces at the object
  and does not hold the line. Detach/revocation clears Held and masks; it does
  not wait for a user thread that may never ack. User lines stay exclusive.
- ControllerOps declares Eoi or AckEoi independently of Edge/Level. Unknown,
  missing or unused handshake hooks fail binding. EOI occurs once on the
  receiving CPU after line-state updates, including unclaimed/held sources.
  Synthetic dispatch issues neither ACK nor EOI. AckEoi is for a known source
  retaining in-service state until EOI; claim-token/mask-before-ACK protocols
  need their own declaration and tests, not a silently reused trigger label.
- Deferred registration additionally requires Masking::Synchronous and
  mask/unmask hooks. Pointer presence cannot promise hardware completion.
  IO-APIC declares Eoi and synchronous masking. Per-instance context supports
  overlapping hardware numbers without global controller state.
- The interrupt object remains the deferred handler: Oneshot, WakeThread,
  existing NeedAck/coalescing/port/timestamp behavior, and the four object
  hooks. The line is the only mask-state writer; its IO-APIC entry remains the
  only mask-bit record. No in-kernel IRQ threads, disable depth or replay
  machine are implied by these interfaces.
- Revocation marks every line with rollback on refusal, unlinks callbacks
  under L1 with preemption off, then publishes the detached binding last
  with release ordering. Object destroy always detaches, including after a
  line-side revocation, so it drains the callback before freeing storage.
- entry.hpp/entry.cpp own the root-handler publication and regular trap
  bookkeeping. enter_trap saves the prior CPU frame on the trap stack and
  raises both scheduler disable counts. leave_trap restores frame/counts
  before architecture preempts or delivers signals. Nested exit restores
  the outer frame. NMI, double fault and machine check remain separate.
- Actual startup is the platform's hook at InitLevel::Irq. Empty generic/arch
  IRQ init calls and the unbound invalid LAPIC controller table are retired.
  Local APIC fixed vectors retain their architecture-owned handling.

Controller adapters, contexts, endpoints and registration storage have explicit
borrowed lifetimes; no new ownership manager hides a missing lifetime rule.
Future hardware must state its real handshake/masking contract and demonstrate
it with adapter tests. Performance changes require the separate measurement
workflow; no speedup is claimed for this rewrite.

## Small concurrent state

For a lifecycle state plus configuration fields set together (the sampler is
the case): exactly one atomic, the state. The other fields stay plain, are
written only while no reader acts on them, and are published by the release
store to the running state. Never pack several fields into one atomic word.
Nor keep a second copy of the same state: the sampler once had the recorder's
own Stopped/Starting/Running atomic beside `Session::ACTIVE`, both meaning
"producers may write", and now `ACTIVE` alone gates them (2026-10-07). A
lock-guarded control-plane state beside it is not a copy: it is what the
control calls check, under their lock.

## Event and Semaphore

Each is named after its model, as in Zircon (`kernel/include/kernel/event.h`,
`semaphore.h`). An `Event` is one bit, so `signal()` sets it and `unsignal()`
clears it. A `Semaphore` is a count, so `post()` adds a unit and `wait()`
takes one. `post()` is the counting form of `signal()`, not its opposite.
Do not rename either pair to match the other (the user asked why, 2026-10-13;
the class comments in `ours/sync/event.hpp` and `semaphore.hpp` give the
answer).

## Time

`kernel/time` has no TimerScheduler layer: `TimerQueue` is the per-CPU timer
engine and does that work itself.

`kernel/time` is a hybrid, the user's call of 2026-10-09 (direction A and
refactor R1 in `.agents/tasks/high-res-timers/DESIGN.md`). The target,
decided before it is built:

- The device layers follow Linux, a deliberate exception: `ClockSource`
  with ratings, `ClockEventDevice` and `TickDevice` after clockevents and
  tick-common.
- The timer engine follows Zircon: the per-CPU `TimerQueue` is the only one
  (`zircon/kernel/kernel/timer.cc`). No hrtimer bases, timer wheel or
  softirq.
- Once a CPU's one-shot device is up, `TimerQueue` is the only writer of
  it, and nothing ticks: the device is armed for the queue's timers and the
  scheduler's preemption deadline, a slot in the queue (Zircon
  `TimerQueue::PreemptReset()`), never a second writer. An idle CPU is woken
  by its own timers alone. A periodic tick serves early boot only, and the
  builds that turn one-shot off.
- After a pass that ran a callback the timers are held off for the pass's own
  length, at most 100 ms (`TimerQueue::m_hold_off_until`): the device is armed
  for no timer sooner than that and a pass that comes meanwhile runs none; the
  preemption deadline is not held off. Without it a
  periodic timer whose callback is slower than its period is due again within
  one period of the pass, and the thread it interrupts keeps only the gap
  between two callbacks. The whole device is held, not the slow timer (the
  user's choice, 2026-10-21), so the other timers on the CPU are late by up to
  the pass before them. Linux holds off only when a timer is already late;
  that trigger does not fire for a timer that restarts ahead of now.
- No tick drives the scheduler: Zircon's tickless model, the user's choice
  of 2026-10-13 (decision ii in
  `.agents/tasks/archive/2610/idle-power/DESIGN.md`). A slice ends at the CPU's
  preemption deadline, the slot in its `TimerQueue`.
  `Scheduler::arm_preemption_deadline()` sets it at every pick, the running
  thread picked again included, from the earliest `ISchedule::next_event()`
  across disciplines down to the picked thread's discipline (or across all
  disciplines when running `IdlePowerThread`), and clears it to `INFINITE_TIME`
  when all answer `none`, so an idle CPU is woken by its timers (including any
  throttled discipline replenishment timer) alone. With no tick to look again
  on, `next_event()` is also where a discipline says when a waiting thread
  should get the CPU by the passing of time alone, as `FairScheduler` does for
  one that owes a little, or that waits for the running thread to owe. A passed
  deadline only asks for a reschedule (`Scheduler::on_preemption_deadline()`,
  Zircon `Scheduler::TimerTick()`); the reschedule charges and rotates. The
  scheduler sets it under its run queue lock, so that lock comes before the
  timer queue's. A periodic tick finds a passed deadline at the next tick.
- A CPU enters one-shot when its own timer device is enrolled, on that CPU,
  and never leaves; it is not a switch of a running tick. The boot option
  `kernel.time.oneshot` decides, so one kernel serves both settings: the dev
  images turn it on by default (the build argument `time_oneshot`), and the
  kernel does nothing one-shot unless the option is there.
- Jiffies advance only from a periodic tick, on their one CPU: the PIT's at
  boot, which the local APIC's calibration counts, and every tick of a
  periodic build. With a one-shot device they stand still, read by nothing
  (the user's choice of 2026-10-13, A in
  `.agents/tasks/archive/2610/idle-power/PLAN.md`). They stay: removing them,
  with the calibration timed by the HPET and the PIT's channel 2 polled where
  there is none, was put to the user and declined (2026-10-23). Do not remove
  them as dead code.
- A CPU whose tick device refuses a deadline gives it up there and then, in
  the context that found out, and takes the best device that has not failed
  (`TickDevice::on_device_refused()`); a global device serves it through a
  `TickBroadcast` group, by IPI. Never by a worker thread: a CPU without a
  timer device has nothing to preempt with, and a worker waits behind
  whatever it is running (2026-10-11).
- The TSC becomes a clock source only when CPUID reports it invariant, after
  Zircon's `pc_init_timer()`, not after Linux's clocksource watchdog.

## CPU hotplug

The user's call, 2026-10-12; the design is in
`.agents/tasks/archive/2610/cpu-hotplug/DESIGN.md`.

- Zircon's sequence (`mp_unplug_cpu_mask()`), one ordered function, not
  Linux's cpuhp state machine: the control thread stops the CPU's Dpc
  workers, asks its idle thread to go Offline, then takes over its timers
  and Dpcs. The idle thread does the CPU's own part, picked by the scheduler
  while it has a pending transition, even over runnable threads.
- Threads pinned to a CPU going offline follow Zircon, not Linux's
  `is_cpu_allowed()`: none may be left to wake there, and one that does
  fails selection's assertion. The Dpc workers are stopped first for that
  reason; there is no "inactive but running" window to allow them in.
- A change of state is done whole or not at all. A stop that times out leaves
  all of the CPU's workers serving, and each level keeps a thread ready so that
  starting it again cannot fail. An online hook answers a `Status`: at the
  first that fails, those before it are undone and the CPU stays Offline
  (2026-12-31).
- The boot CPU, which owns jiffies and takes every device interrupt, never
  goes offline.
- Subsystems take part through CPU hotplug hooks registered in their own
  files (`ours/cpu_hotplug_hook.hpp`, a level each: AddressSpace, Tick,
  Timers, Ipi), walked up one way and down the other. AddressSpace, the
  lowest, is the arch's: a CPU coming back moves off the trampoline's page
  tables onto the kernel's before any other hook runs, and only after
  `come_back()`'s claim, before which nothing may take a lock
  (2026-10-30). Only the CPU's own steps
  (deactivate, the online mask) are named in the idle thread. A subsystem
  whose control path touches every online CPU takes `cpu_hotplug_lock()`
  before its own lock (the sampler does, and so does `irq_rcu_synchronize()`,
  whose wait lasts as long as the longest span with interrupts off on any
  online CPU: nothing that can run under the lock may wait for it), so task
  never depends on it (the
  user's call, 2026-10-13, after the first version called each subsystem by
  name).
- The AP start-up path (`CPU_INIT_CODE`, the trampoline buffer) stays after
  boot only with the build argument `cpu_hotplug`; without it it is freed
  as init code and `take_cpu_offline()` answers NotSupported (the user's
  call, 2026-10-13).
- Every CPU a thread is moved to is sent a reschedule, as a wakeup's target
  is: an idle CPU sleeps until something wakes it, and with no tick that
  could be a second away (`Scheduler::Current::deactivate()`, 2026-10-14).

## Idle

The user's call, 2026-10-13 (deep idle and tickless both,
`.agents/tasks/archive/2610/idle-power/DESIGN.md`).

- An idle CPU waits in MWAIT, C1 for now, on a per-CPU monitor word alone
  on its cache line when CPUID reports MONITOR, and in HLT otherwise
  (`IdlePowerThread` / `ArchIdlePowerThread::idle()`), one wait per call: the
  idle loop looks again at its run queue and transition whatever ended it.
- A reschedule to a CPU waiting on its word writes the word instead of
  sending an IPI (`ArchIdlePowerThread::wake()` in `arch_mp_reschedule()`),
  after Zircon's `arch_mp_reschedule()` and
  `ArchIdlePowerThread::EnterIdleState()` (`zircon/kernel/arch/x86/mp.cc`). The
  word says Waiting only inside `idle()`, so a waker that finds it so knows the
  target is the idle thread, and that its loop will see what it was woken for.
- Which state each wait enters is the governor's
  (`idle_states::IdleStates::pick()`, `kernel/arch/x86/lib/idle_states`):
  Zircon's rule, the deepest enabled state whose exit latency is under three
  times the expected idle time, with the expected time the last idle
  stretch bounded by the time until the CPU's next deadline (2026-10-14).
  The states are a table per processor model, cut to those CPUID leaf 5
  reports, found once on the boot CPU before any other starts. Only C1 is
  enabled, as in Zircon. A CPU without ARAT (CPUID leaf 6) keeps C1 alone,
  since its local APIC timer stops in anything deeper; handing the deadline
  to a broadcast device instead is not built (2026-10-23).
- QEMU's TCG runs MWAIT as a PAUSE with more than one CPU, and its leaf 5
  reports no C-states: the path is tested there with `CPU=Nehalem,+monitor`
  or `Skylake-Client,+monitor`, but what it saves is not.

## Prof

The user's call, 2026-10-02; the design is in
`.agents/tasks/archive/2610/prof-sampler-object/DESIGN.md`.

- Profiling is a kernel object userspace holds, after Zircon's
  `SamplerDispatcher` and `ThreadSampler`
  (`zircon/kernel/lib/thread_sampler/`): created from the System resource
  slot SAMPLING (15), at most one session system-wide, ended when its last
  handle closes. Nothing samples and nothing is allocated while no session
  runs: no hook on the tick path, no buffers built at boot.
- A per-CPU `time::Timer`, armed only while a session runs, triggers
  samples. The PMU is not a sampler source; it returns later as a facility
  of its own, as Zircon's perfmon is.
- Both user and kernel stacks, chosen in the config. User stacks follow
  Zircon: the timer only marks the thread, which walks its own stack by
  frame pointers on its way back to ring 3. Kernel stacks are unwound in the
  timer interrupt with `.eh_frame`, a deliberate departure: Zircon does not
  sample kernel stacks.
- Kernel facts (current CPU, thread, time, output) never go through an arch
  seam. The core (`//kernel/lib/sampler:core`: `KernelUnwinder`,
  `walk_frame_pointers()`, `Recorder`) is host-testable and takes them as
  arguments; arch supplies only pc, sp, fp and privilege level from a frame.
  Walking a stack and storing it are separate (2026-10-07): the unwinder or
  the walk turns a stack into addresses, and the recorder only stores them.
- User code keeps a frame pointer in leaf functions too
  (`-mno-omit-leaf-frame-pointer`, `//build/config:frame_pointers_in_leaves`),
  so the frame-pointer walk of a user stack never skips a leaf's caller (the
  user's call, 2026-10-07: always, not only in a profiling build). Kernel
  code keeps the default; its stacks unwind through `.eh_frame`.
- The whole sampler is `kernel/lib/sampler`, named like its namespace
  `sampler`, in the place Zircon keeps its `ThreadSampler`
  (`kernel/lib/thread_sampler`; the user's calls, 2026-10-05 and 2026-10-07).
  One library, two targets: `:core` (the `Recorder`, its buffers, the
  frame-pointer walk, the dump format; builds on the host, with the tests
  and `prof-fold` in `cli/`) and `:sampler` (the `Session`: timers,
  buffers, unwind index, state; kernel-only). The core is not moved into
  the kernel-only target: that would lose its host tests. Not
  `kernel/kernel`: that holds what the kernel needs for itself, and a
  session is a facility user space asks for. `kernel/kernel/task` and
  `kernel/object` both call it.
- There is no separate `kernel/lib/prof`: its record buffers and sink were
  the sampler's alone and live in `:core`, and its trace sites, for a
  tracer never written, were deleted (the user's call, 2026-10-07).
