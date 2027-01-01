# kernel-cpp-design-review: TASK: threads, scheduler, wait queues, per-CPU workers

All paths are relative to the repository root. Nothing was built or run; `verified` means the code and its callers were traced by reading and grep.

## Coverage

**Read fully**
- `kernel/include/ours/task/`: every header, `concept/arch_thread.hpp` included. `fair.hpp` for context only.
- `kernel/kernel/task/`: thread, scheduler, scheduler_impl.hpp, scheduler_pi, scheduler_domains, scheduler_features, deadline, steal_policy, owned_wait_queue, wait_queue_base, wait_queue, preemption_state, cpu_hotplug, idle_power_thread, init, dpc, ipi_service, cpu_stopper, irq_rcu. `fair.cpp` for context only.
- `kernel/include/ours/`: cpu, cpu_mask, cpu_hotplug_hook, dpc, ipi_service, ipi_event.
- `kernel/lib/sched_domain/include/sched_domain/sched_domain.hpp`; `kernel/lib/sched_checker` headers and `src/checker.cpp`.
- `kernel/top/`: main, panic, handoff, crash_record.cpp, boot_options.

**Opened in part**, to check a finding: `mm/object_cache.hpp`, `mm/stack.{hpp,cpp}`, `ustl/rc.hpp`, `ustl/bitset.hpp`, `sync/seqlock.hpp`, `boot/options.hpp`, `object/thread_dispatcher.cpp`, `arch_vm_aspace.cpp`, `io_bitmap.cpp`, `tests/dpc_test.cpp`, `tests/hotplug_test.cpp`.

**Not opened**: round-robin (out of scope), `kernel/kernel/task/BUILD.gn` and `tests/*`, the host tests of `sched_domain` and `sched_checker`, `top/crash_record.hpp`.

**Records checked**: sched-ops-table, sched-core, ischedule, deadline-pi, `docs/repairs/`, `docs/changes/`, open tickets.

## Shape of the subsystem

- `Scheduler` is one per CPU. It owns the run queue lock, the clock, current/previous/idle thread, the migration list and the discipline objects (`FairScheduler`, `DeadlineScheduler`) behind `ISchedule`.
- `Thread` owns its stack, name, address space pointer, signals and state, and embeds `SchedulerState` (336 bytes), `WaiterState`, `TaskState` and `PreemptionState`.
- `SchedulerState` holds a thread's affinity, `Profile` (base, inherited, effective), `Placement` (CPU and queue state in one atomic) and one sub-struct per discipline.
- `WaitQueueBase` keeps waiters in a keyed tree. `OwnedWaitQueue` adds an owner and carries priority inheritance along the thread/queue chain. `Scheduler::Pi` moves the deadline part along the same chain.
- `DpcRunner`, `IdlePowerThread`, `IpiService` and `CpuStopper` are per-CPU services; `cpu_hotplug.cpp` sequences them.
- `sched_domain` is a pure topology library. `sched_checker` is an observer on top of the scheduler.

The area is mostly in good shape: `Placement`, the `StateMachine {current, target}` of `IdlePowerThread`, `RunQueueGuard`, `IrqRcu` and `sched_checker` are good models. The weak spots are the thread's lifetime ends, the PI code's repeated arithmetic, and state told by sentinels.

## Findings

### TASK-1 [Bug] [High] Every freed thread runs `~Thread()` twice
- **Where**: `kernel/kernel/task/thread.cpp:514-517`; `kernel/mm/include/ours/mm/object_cache.hpp`, `put()`.
- **Sequence**: a thread exits, and its Dpc or its joiner calls `destroy()` (thread.cpp:973, 432). Line 514 runs `this->~Self()`. If the thread is not `NoFree`, line 516 calls `THREAD_CACHE.put(this)`, which runs `object->~T()` again and then frees the storage. `deallocate()`, in the same class, is the call that frees without destroying.
- **Why nothing breaks today**: each member tolerates it. `Rc::release()` exchanges its pointer with null, and `~Stack()` was written idempotent for this reason. A later member whose destructor is not idempotent would double-free on every thread exit. Destroying an object after its lifetime has ended is undefined in any case.
- **The opposite end has the mirror image**: `spawn_etc()` constructs the Thread (131) before `m_stack.init()` can fail (133-136), and `spawn()` then calls `deallocate()` (190), so that Thread is never destroyed. No member holds anything at that point.
- **Record**: `docs/changes/261128/mm.md:147,176` notes the double call and leaves it as outside its scope. There is no ticket and no repair item. `verified`

### TASK-2 [Bug] [Medium] A CPU whose Dpc workers fail to stop in time stays online without them
- **Where**: `kernel/kernel/task/cpu_hotplug.cpp:77-79`; compare 82-87, where the next failure does restart them.
- **Sequence**:
  1. `take_cpu_offline(3, deadline)` calls `stop_workers(3)`, which sets `m_stopping` on the Normal queue (dpc.cpp, `Queue::stop()`).
  2. The worker is inside a long Dpc, so the wait ends in TimeOut and `take_cpu_offline()` returns. CPU 3 is still online and Active.
  3. The worker finishes its Dpc, sees `m_stopping` and leaves. Nobody starts another.
  4. A thread exits on CPU 3 and queues its Dpc there (thread.cpp:993). It is never served: a detached thread is never freed, and a joiner waiting on `exited()` waits for good, or until its deadline.
- It lasts until somebody retries the offline and that one succeeds or restarts the workers.
- **Record**: `docs/changes/261223/kernel-task.md`, "Deliberately not done". No ticket or repair item tracks it. `verified`

### TASK-3 [L] [Medium] The concept `PropagatingStream` accepts every pair of types
- **Where**: `kernel/include/ours/task/owned_wait_queue.hpp:16-20`; used at hpp:253, 262 and owned_wait_queue.cpp:822, 864.
- **What**: `requires { (A && B) || (C && D); }` checks that the expression compiles, not that it is true. A stand-alone copy with `static_assert(P<int, char>)` compiles.
- **Harm**: a thread-to-thread or queue-to-queue edge passes the constraint, takes the `else` branch of `THREAD_TO_OWQ`, and fails deep in the body, if at all.
- **Replacement** (one definition, no call site changes):
```cpp
// before
concept PropagatingStream = requires {
    (std::is_same_v<Upstream, Thread> && std::is_same_v<Downstream, OwnedWaitQueue>) || (...);
};
// after
concept PropagatingStream =
    (std::same_as<Upstream, Thread> && std::same_as<Downstream, OwnedWaitQueue>) ||
    (std::same_as<Upstream, OwnedWaitQueue> && std::same_as<Downstream, Thread>);
```
- `verified`

### TASK-4 [L] [Medium] `HaltClock` re-implements `sync::SeqCount`
- **Where**: `kernel/kernel/task/idle_power_thread.cpp:31-89` (struct, `begin_write()`, `end_write()`, two writers) and the hand-written retry loop in `halted_time()` (110-134).
- **What**: `kernel/include/ours/sync/seqlock.hpp` has `SeqCount` for exactly this case, "callers that already have a single writer". The local copy repeats its fences and loses its check for overlapping writers. `SeqCount` has no other user in `kernel/`.
- **Replacement** (2 writers, 1 reader):
```cpp
class HaltClock {
  public:
    auto start(i64 now) -> void {
        m_sequence.write([&] { m_since_ns.store(now, std::memory_order_relaxed); });
    }
    [[nodiscard]] auto finish(i64 now) -> i64;        // returns how long the halt lasted
    [[nodiscard]] auto total(i64 now) const -> i64 {  // the halt in progress included
        auto const [halted, since] = m_sequence.read([&] {
            return std::pair{m_halted_ns.load(std::memory_order_relaxed),
                             m_since_ns.load(std::memory_order_relaxed)};
        });
        return since != 0 && now > since ? halted + (now - since) : halted;
    }
  private:
    sync::SeqCount m_sequence;
    std::atomic<i64> m_halted_ns{};
    std::atomic<i64> m_since_ns{};
};
```
- **Constraint**: the host monitor finds `HALT_CLOCK` by its symbol, checks its 24 bytes and decodes it by offset as `<I4xqq` (`tools/ours/monitor/model.py:31-36, 86-88`). The member order above keeps symbol, size and offsets, provided `SeqCount` stays one `u32`. `verified`

### TASK-5 [L] [Medium] The inherited-profile rules are written out once per holder
Collides with deadline-pi (these files are its subject). Same behaviour, so it can follow that work.
- **Where**
  - Apply a delta and recompute the tightest deadline: owned_wait_queue.cpp, `complete_propagate()`, once for a queue over `m_waiters` and once for a thread over `m_owned_wait_queues`. The two blocks differ only in the loop.
  - Sum from scratch, for the audit: `ipv_is_the_waiters_sum()` and `inherited_is_the_owned_sum()`, same file.
  - "Any utilization means Deadline, capped": `recompute_effective_profile()` (scheduler_profiles.hpp:177-197) and `Pi::common(OwnedWaitQueue)` (scheduler_pi.cpp:221-231).
  - `inheritable_of(Profile const &)` (owned_wait_queue.cpp:57-77) is a free function about `Profile` alone.
  - `complete_propagate(InheritedProfile const *added, *lost)` tests for null, and both callers (cpp:381, 860) always pass addresses.
- **Harm**: one rule, "a holder with no utilization has `min_deadline == max()`", is kept in four places. A change to one of them shows up only when the debug audit runs.
- **Replacement**: put the rule in `InheritedProfile`, and let each holder supply only its contributions.
```cpp
struct InheritedProfile {
    constexpr auto operator+=(InheritedProfile const &) -> InheritedProfile &;  // sums, min deadline
    template <std::invocable F>   // |tightest| walks the contributors, only when needed
    constexpr auto apply(InheritedProfile const &added, InheritedProfile const &lost, F tightest)
        -> void;
    [[nodiscard]] constexpr auto as_effective(Weight own) const -> EffectiveProfile;
};
constexpr auto Profile::inheritable() const -> InheritedProfile;
```
  2 apply sites, 2 audits, 2 effective sites, 3 uses of `inheritable_of()`; the two pointers become references. `verified`

### TASK-6 [L] [Medium] `scheduler_pi.cpp` repeats its bodies per sink kind
Collides with deadline-pi.
- **Where**: `kernel/kernel/task/scheduler_pi.cpp`, the `if constexpr (std::is_same_v<Target, Thread>)` pairs in `upstream_thread_base_profile_changed()` (about 290-340), `join_node_to_pi_graph()` (about 375-402) and `split_node_from_pi_graph()` (about 424-470).
- **What**: in the first, some 20 lines appear twice. The copies differ in three things: where the `DeadlineDynamicState` lives, which test says "not the end of the chain" (`m_has_pi_edge` against `m_owner != nullptr`), and which utilization applies (`deadline.utilization` against `uncapped_utilization`).
- **Harm**: a fix to the lag scaling has to be made twice, and the compiler does not notice when only one is.
- **Replacement**: file-local overloads that answer those three questions, and one body.
```cpp
struct Sink { DeadlineDynamicState &dl; bool is_end; };
auto sink_of(Thread &) -> Sink;
auto sink_of(OwnedWaitQueue &) -> Sink;
constexpr auto sink_util(Thread const &, EffectiveProfile const &) -> Utilization;
constexpr auto sink_util(OwnedWaitQueue const &, EffectiveProfile const &) -> Utilization;
auto read_cbs(Thread const &, ...) -> SinkSnapshot;          // read_thread_cbs()
auto read_cbs(OwnedWaitQueue const &, ...) -> SinkSnapshot;  // read_owq_cbs()
```
  The overloads touch private members, so they belong in `Scheduler::Pi`, which is already the friend. 3 functions change. `join_node`'s "is the target the sink" test (about 350-355) uses `is_end` too. `verified`

### TASK-7 [L] [Medium] The PI chain cursor is two nullable pointers, in four functions
- **Where**: `kernel/kernel/task/owned_wait_queue.cpp`: `complete_propagate()` (889 on), `lock_pi_chain_common()` (1042-1123), `walk_holds()` (1133-1161), `unlock_pi_chain_common()` (1172-1214).
- **What**: "a thread and a queue alternate, so exactly one of the two is set until the chain ends" is a comment, not a type. Each function starts the pair, tests it in order, swaps it by hand, and turns the node into `void const *` for identity.
- **Harm**: both set, or the wrong one cleared, compiles. The swap is written six times.
- **Replacement**: one private value type; 4 functions use it. No lock order or interface changes.
```cpp
class ChainNode {               // a thread, a queue, or the end of the chain
  public:
    ChainNode() = default;
    explicit ChainNode(Thread *);
    explicit ChainNode(WaitQueueBase *);
    explicit operator bool() const;
    auto operator==(ChainNode const &) const -> bool = default;
    auto lock() const -> sync::ChainSpinLock &;
    auto next() const -> ChainNode;     // reads under this node's lock
    auto as_thread() const -> Thread *;
};
// walk_holds() becomes
auto node = ChainNode{start}.next();
for (usize i = 0; i < count && node; ++i, node = node.next()) {
    if (node == wanted) { return true; }
}
return false;
```
- The same step can fold the "lock the head, then its chain, and give the head back on failure" sequence, written four times in `lock_for_owner_replacement()` (490-499, 515-529, 554-572, 589-598), into one counterpart of `unlock_chain_from()`. `verified`

### TASK-8 [L] [Medium] `with_thread_rq()` drops its callback's answer, so callers use captures and sentinels
- **Where**: `kernel/kernel/task/scheduler_impl.hpp:48-66`. All 3 callers: `enforce_affinity()` (scheduler.cpp:507-536), `kick_thread()` (scheduler.cpp:541-549), `Pi::common()` (scheduler_pi.cpp:166-214).
- **What**: each caller declares `INVALID_CPU_NUM` or `bool was_queued = false` outside and writes it from the lambda. In `enforce_affinity()`, `was_queued` and `running_on` encode three outcomes and can represent four.
- **Replacement**:
```cpp
template <typename Option, std::invocable<RunQueueGuard<Option> &> F>
static auto with_thread_rq(Thread &thread, F f) -> decltype(auto);   // `return f(guard);`

auto const cpu = Impl::with_thread_rq(thread, [&](auto &) -> ustl::Option<CpuNum> {
    if (!thread.is_state_running()) { return ustl::none(); }
    return ustl::Option<CpuNum>{thread.curr_cpu()};
});
```
  `enforce_affinity()` returns a small enum: Stays, Detached, RunningHere. `verified`

### TASK-9 [L] [Medium] "First CPU that satisfies X" is hand-made over `for_each`
- **Where**: `kernel/kernel/task/deadline.cpp:61-67, 348-353, 361-378`. Fair has the same three (see the Fair section).
- **What**: `CpuNum found = INVALID_CPU_NUM; mask.for_each([&](cpu) { if (found == INVALID_CPU_NUM && ...) found = cpu; })`. `BitSet` has `find_nth_set()` and `for_each()` but no search that stops, so the walk goes on over the rest of the mask after the answer is known.
- **Replacement**: one member on `ustl::BitSet`.
```cpp
template <typename Predicate>
[[nodiscard]] constexpr auto find_if(Predicate &&predicate) const -> ustl::Option<Index>;

if (auto const cpu = (group.span & idle).find_if([&](CpuNum const c) {
        return !except.test(c) && Scheduler::of(c).num_runnable() == 0;
    })) { return CpuMask::of(*cpu); }
```
  3 sites here, 3 in Fair, and many tests that pick "another online CPU" the same way. It touches ustl; check that `bitset.hpp` may include `option.hpp`. `verified`

### TASK-10 [L] [Medium] Four copies of the atomic CPU-mask update
- **Where**: `kernel/include/ours/cpu.hpp:50-58`; `kernel/kernel/task/scheduler.cpp:463-474`; `kernel/kernel/task/ipi_service.cpp:66-76`; `kernel/arch/x86/mm/arch_vm_aspace.cpp:24-37`.
- **What**: the same compare-exchange loop, each with a comment that explains it again and names one of the others. They differ in the success order (release or seq_cst, relaxed, release, seq_cst), which is the only part worth reading at each site.
- **Replacement**: beside `CpuMask` in `cpu_mask.hpp`:
```cpp
/// Sets or clears |cpu|'s bit and leaves the others as other CPUs put them.
inline auto assign_bit(std::atomic<CpuMask> &mask, CpuNum cpu, bool value,
                       std::memory_order success) -> void;
```
  4 sites, orders unchanged. `verified`

### TASK-11 [D] [Medium] A wait's state is spread over five fields and one unwritten rule
- **Requirement**: for one wait, say whether the thread waits, who may end it (notify, timeout, signal), whether somebody already has, and what it is answered.
- **Current state**: `WaiterState` (`kernel/include/ours/task/wait_queue_base.hpp:129-142`) has `m_waitqueue` (nullable), `m_blocked_status`, `m_interruptible`, `m_has_pi_edge` beside `m_pi_profile`, and `m_wait_mode`; `Thread::m_state` says Parked or Sleeping.
  - "Parked, and `wait_queue()` is null" means "a waker has claimed it and is on its way to the PI lock". No field says so. Three places interpret it: `suspend_or_kill()` (thread.cpp, Parked case, about 323-343), `try_unpark_thread()` (wait_queue_base.cpp:151-157) and `handle_timeout()` (wait_queue_base.cpp:277-281).
  - A sleeping thread also has a null queue, so the null has a second meaning, told apart by `m_state`.
  - `m_blocked_status` holds the previous wait's answer until this one is ended. `Status::ShouldWait` stands in for "no answer yet", and only on the sleep path (thread.cpp:698).
- **Harm**: representable and meaningless: an interruptible wait in no queue; `m_has_pi_edge` set with an empty `m_pi_profile`; a stale status read as this wait's answer. No failing sequence was found. The evidence is the three long comments that re-derive one rule, and the code that must agree with them.
- **Constraints**: a notify dequeues under the queue lock alone and takes the PI lock afterwards; a timeout only tries the PI lock; the waiter's edge is taken back under the whole chain. `verified` for the readers, `judgement` for the harm.

### TASK-12 [D] [Low] A thread's affinity can change source while another CPU reads it
- **Requirement**: affinity is written under the thread's PI lock and read under a run queue lock alone (`is_movable()`, scheduler.cpp:68-73; `is_misplaced()`, 82-88).
- **Current state**: `CpuAffinity` (`kernel/include/ours/task/scheduler_state.hpp:37-129`) keeps two atomic masks and two plain pointers that say which mask counts. The comment at 120-124 gives the unlocked read as a reason the masks are atomic. `set_affinity_hard()` (62-65) stores the mask relaxed and then writes the pointer plainly.
- **Harm**: a data race on the pointer, which is undefined whatever it points at. A reader that sees the new pointer and not yet the new mask reads the initial mask, every CPU (37-41), so a steal may put the thread on a CPU the caller has just excluded. `enforce_affinity()` takes the run queue lock next and moves it off again, so the visible effect is an extra move. sched-core (DESIGN.md:128) settled this path on "the masks are atomics" and does not mention the pointers.
- The hard pointer has two values in practice: its own mask, or `Cpu::online_mask_live()` (scheduler.cpp:271, the only caller). `set_affinity_soft_shared()` has no caller.
- **Constraints**: a thread with no hard affinity widens as CPUs come up, without a write to every thread; readers hold no PI lock. `verified`

### TASK-13 [D] [Medium] "No deadline yet" is told by opposite sentinels
Collides with deadline-pi.
- **Requirement**: a `DeadlineDynamicState` either has an active period or has none.
- **Current state**: none is a finish time of 0 at `deadline.cpp:97`, `scheduler_pi.cpp:86, 103, 135, 244, 285, 430` and `wait_queue_base.cpp:28`; it is `SchedTime::max()` at `scheduler_pi.cpp:22, 122, 138, 287`. Line 285-287 converts one into the other. Line 103 also asks for an empty slice, the others do not.
- **Harm**: a missed conversion is silent. A 0 that reaches `std::min()` is the earliest deadline there is; a `max()` that reaches `dl.finish_time > 0` is an active period in the far future. No such path was found today.
- **Constraints**: the two empty values make `min()` and "zeroed is empty" work without branches; the struct is copied and reset as a whole on the PI path. `verified`

### TASK-14 [D] [Medium] A Dpc's owner is read outside the lock that changes it
- **Requirement**: `cancel()` finds a queued Dpc on whichever CPU holds it, also after its CPU went offline.
- **Current state**
  - `DpcRunner::cancel()` (dpc.cpp:261-265) reads owner CPU and level with no lock and then takes that queue's lock. `take_over()` rewrites both under the two queue locks.
  - `DpcRunner::enqueue()` (dpc.cpp:254-259) reads the CPU number and then the CPU's runner, two lookups with nothing keeping the thread on its CPU.
  - `State::Running` is never entered: `mark_running()` (dpc.hpp:172) has no caller. The contract at dpc.hpp:148-154 still promises BadState for it, while `do_work()` explains that NotFound is answered instead.
- **Harm**: (1) `cancel()` reads owner 3, CPU 3's list moves to CPU 1, `cancel()` locks queue 3 and unlinks a node of queue 1's list without queue 1's lock. (2) A migration between the two lookups in `enqueue()` records owner A on B's queue, and a later `cancel()` does the same. (3) A caller told NotFound frees a Dpc that may be running.
- **Reach today**: latent. `cancel()` has no caller; the only `enqueue()` outside tests runs with preemption off (thread.cpp:993).
- **Constraints**: a Dpc may be destroyed by its own callback, so nothing may be written to it after the call starts. `verified`

### TASK-15 [D] [Medium] The idle thread is told apart by comparison in fourteen places
Collides with sched-ops-table and ischedule, which reshape the dispatch these sites sit in.
- **Requirement**: when no discipline has a thread, a CPU runs one that is in no queue, ranks below everything and is never charged or moved.
- **Current state**: its profile says `Discipline::Normal`. That it is idle is told by `is_idle_thread()` and by `m_idle_thread`. Sites that must remember: scheduler.cpp:300, 588, 619, 685, 721, 737, 781, 819, 909, 927, 936, 1010; deadline.cpp:261; fair.cpp:450.
- **Harm**: a site that asks `discipline()` and forgets the test treats the idle thread as Fair's. `outranks()` is guarded by hand at 909, 927 and 936 for that reason. No missing guard was found.
- **Constraints**: the idle thread must exist before any discipline runs and must not go through a queue; `DISCIPLINES_BY_RANK` lists queues only. sched-ops-table's DESIGN.md does not mention the idle thread. `verified`

### TASK-16 [D] [Medium] Deadline carries its own copy of the placement and balancing walk
- **Requirement**: each discipline decides what its load is and whom it takes (settled in ischedule).
- **Current state**: `find_idle_peer()` (deadline.cpp:43-74) is `FairScheduler::find_idle_peer()` (fair.cpp:416-444) line for line, with no load in it. The idle probe of the cache domain (deadline.cpp:346-357, fair.cpp:476-487) is identical. `balance()` (deadline.cpp:404-506, fair.cpp:536-634) has the same period gate, domain walk, mean, victim choice and pull skeleton, over `Utilization` in one and `Weight` in the other. Each class also has its own `INSTANCES` table.
- **Harm**: about 150 lines to change twice. They already differ: Fair asks for a margin before it crosses a NUMA node (fair.cpp:509), Deadline does not, and nothing says whether that is meant.
- **Constraints**: `fair.cpp` is the user's; the load types differ; Fair passes over its nominated thread. `verified`

### TASK-17 [L] [Low] Scope types for preemption: one written twice, one missing
- **Where**: `kernel/include/ours/task/auto_preempt_disabler.hpp:18-61, 72-114`; `kernel/kernel/task/thread.cpp:556-558, 574-576, 585-587, 598-600`.
- **What**: `AutoPreemptDisabler` and `AutoEagerReschedDisabler` are the same class over two pairs of calls, each with an unscoped `enum DeferType`. The four functions of `Thread::Current` pair the calls by hand, three of them with `enable_preemption_delay_resched()`, for which no scope exists.
- **Replacement**: one template over the pair, with the public names as aliases.
```cpp
template <void (PreemptionState::*Take)(), void (PreemptionState::*GiveBack)()>
class PreemptionHold { /* today's body, once */ };
using AutoPreemptDisabler =
    PreemptionHold<&PreemptionState::disable_preemption, &PreemptionState::enable_preemption>;
using AutoEagerReschedDisabler = PreemptionHold<&PreemptionState::disable_eager_reschedule,
                                                &PreemptionState::enable_eager_reschedule>;
using PreemptHoldNoFlush = PreemptionHold<&PreemptionState::disable_preemption,
                                          &PreemptionState::enable_preemption_delay_resched>;
```
  3 hand pairs take the new alias, `yield_to()` takes `AutoPreemptDisabler`; `irq/entry.cpp:25-36` splits its pair over two functions and stays. The forward declaration in `task/types.hpp:23` becomes the alias. `verified`

### TASK-18 [L] [Low] `Puller` tells "has it looked, and since when" by two references
- **Where**: `kernel/include/ours/task/schedule.hpp:126-138`; `note_look()` and `Scheduler::balance()` in `kernel/kernel/task/scheduler.cpp:147-153, 405-435`.
- **What**: `bool &m_looked` and `TimePoint<> &m_look_start` point at two locals of `balance()`. The time means something only when the flag is set.
- **Replacement**: `ustl::Option<TimePoint<>> &m_look_start`; `note_look()` fills it when it is none, and `balance()` tests it once. 1 constructor call. sched-ops-table keeps `Puller`. `verified`

### TASK-19 [L] [Low] The steal options tell their kind by index and "not given" by a number
- **Where**: `kernel/top/boot_options.cpp:120-152`; `kernel/include/ours/boot/options.hpp:204-214, 253`; `kernel/include/ours/task/steal_budget.hpp:98-107`.
- **What**: the loop treats `i == 0` as the boolean option in three places (a `static_assert` in steal_policy.cpp:40 holds the enum to that). "Not given" is `0xFFFFFFFF`, so a user who types that number is told "is not a count". `find_knob(name, Knob &)` returns `bool` and writes an out-parameter; its only callers are in `kernel/kernel/task/tests/steal_budget_test.cpp`.
- **Replacement**: `std::array<ustl::Option<u32>, NUM_STEAL_OPTIONS> m_steal`; read the boolean option before the loop with the same `parse_bool()` rule as `apply_flag()`, and loop over the counts only; `find_knob(name) -> ustl::Option<Knob>`. 1 production reader (`steal_policy.cpp:49`). `verified`

### TASK-20 [D] [Low] A run queue walk loads the tree links and the key from different cache lines
Judgement, not measured. sched-tree and ischedule do not discuss layout.
- **Access pattern**: every enqueue descends the tree comparing keys, and Fair's pick and next-event walks step through the waiting threads; each visited node costs its links plus its key.
- **Current state**: offsets in `SchedulerState` from today's dbg object file: links 40-71, `m_metrics` 72, `m_profile` 88, placement 216, `m_fair` 240 (`vdeadline` at 256), `m_deadline` 304. Inside `Thread` (912 bytes) that is at least two lines per node, and three when the weight in `m_profile` is read too. In `Scheduler`, `m_prev_thread` (336), written on every switch, sits next to `m_num_runnable` (320) and the domain pointers (352, 360), which other CPUs read when they place or steal.
- **Harm**: unknown until measured; queues are usually short.
- **Constraints**: the hook must be a direct member (comment at scheduler_state.hpp, "The queue hooks stay out of them"); the per-discipline sub-structs are the user's shape; `tools/ours/emu/lldb_ours.py` depends on member layout.

## Repeated patterns

| Pattern | Count | Example |
|---|---|---|
| `static_cast<usize>(enum)` or `usize(enum)` where the convention is `std::to_underlying` | 11 | `dpc.cpp:224`, `scheduler.hpp:227`, `cpu.hpp:115` |
| `return 0` for a null pointer, `0` for a null function pointer | 4 | `thread.cpp:179, 185, 188, 191` |
| `INVALID_CPU_NUM` as "none" in a local, tested later | 8 in deadline.cpp, scheduler.cpp and scheduler_pi.cpp | `deadline.cpp:449`; most go with TASK-8 and TASK-9 |
| `fn` + `void *` used only during the call | 5 calls of `IpiService::sync_exec()`, 3 cast the context back | `arch_vm_aspace.cpp:471`. A typed front that takes the callable by reference, over the same trampoline, removes the casts; `Range` and `FlushContext` become captures |
| Loop over the first `count` of a batch array | 3 | `scheduler.cpp:178`; `std::span{batch}.first(count)` |
| Loop over `0..MAX_CPU` that tests a mask | 3 in sched_domain.hpp, 1 in checker.cpp | `sched_domain.hpp:467`; `mask.for_each()` |
| A plain read beside a `read_once` rule | 3 | `Thread::state()` (thread.hpp:264), `check_kill_signal()` and `check_kill_or_suspend_signal()` (412-425); `signals()` states why it needs `read_once` |
| `Status` with an out-parameter | 1 interface | `Thread::join(i32 *retcode, ...)`, thread.hpp:178. An interface, so the user's to decide |

The waiter key is also computed twice (`wait_queue_base.cpp:187-190` and `210-213`), and the "lock or give up once cancelled" timeout body twice (`thread.cpp:671-694`, `wait_queue_base.cpp:263-284`).

## Deliberate, keep

- `Thread::StartRoutine`, `Dpc::Func` and the trampolines as plain function pointers: they outlive the call and must not allocate.
- `spawn()` returning a raw `Thread *`; a `JoinHandle` was considered and rejected.
- `SchedTime` being the same type as `SchedDuration`; the generated weight table with its `static_assert`s.
- `Placement` and `IdlePowerThread::StateMachine` as one atomic value each.
- `Thread::State` still saying Ready and Running beside `Placement`: recorded in sched-core, DESIGN.md:130.
- `RunQueueGuard::unguard()` and the raw release in `switch_context()`: the lock changes hands there.
- The circular `SchedGroup` ring, chosen in ischedule, though its storage is contiguous.
- `STEAL_OPTIONS` repeating the knob names: a `static_assert` ties the two.
- `Cpu::possible_mask()` returning a mutable reference: `srat.cpp:196` fills it, and its comment says so. `Cpu::STATES` keeps an unused slot for Online that `immutable_mask(State::Online)` would answer, but the function is private and no caller asks.
- `STATES[Active]` and `STATES[Idling]` side by side: placement reads both, so splitting them gains nothing.
- `Thread::Current::fault()` asking the user thread's process for its address space (thread.cpp:1011-1028) while the switch uses `m_aspace`: `create_kernel_thread()` sets both from one source before the first resume, and they do not part after. The comments do disagree on what a null `m_aspace` means: "kernel thread" (thread.hpp:276-280) or "nobody attached one yet" (thread.cpp:143-150).
- `sched_checker`: state, locks and evidence are each in one place; nothing to change.

## Fair

No edit is proposed for these files.
- The three "first idle CPU" walks of TASK-9 are at fair.cpp:431, 478 and 491.
- TASK-16 lists what Deadline duplicates from Fair.
- `m_num_queued` not going down when a running thread sleeps is already T-0005. No new bug was found.

## Questions about scaffolding

- **`CpuStopper`**: unwired; its defects are recorded (`docs/repairs/260926/kernel-task.md` item 5, and the archived cpu-hotplug RESULT.md:35). Is it still planned for moving a running thread at an affinity change?
- **`AutoMigrateDisabler`**: an empty constructor and destructor, and no user. What should it hold off?
- **`Timeslice::evaluate()`, `has_extension()` and bit 31** against `PreemptionState::TIMESLICE_EXT_BIT` and `m_timeslice_extension`: the mutex uses only the second. Is the first meant to replace it?
- **`Dpc::State::Running`**: is it to be entered one day, or is NotFound the contract (TASK-14)?
- **`Thread::Flags::{Interruptible, SignalPending, Restricted}`, `State::Waking`, `IdlePowerThread::State::Suspend`**: no writer was found in the files read.
- **`EnqueueOptions`/`DequeueOptions` values documented "Read by no discipline"**, and `SCHED_FEATURE_*` in `scheduler_config.hpp` beside the real switches `SCHED_DELAY_DEQUEUE` and `SCHED_UNPARK_PREEMPT`: which set is the plan?
- **`PreemptionState`'s TODO "from per thread to per scheduler"**: also item 4 of the 260926 repairs. TASK-17 would survive either way.
