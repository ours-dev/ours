/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_HPP
#define OURS_TASK_SCHEDULER_HPP 1

#include <ours/lockdep.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/platform/timer.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/fair_scheduler.hpp>
#include <ours/task/run_queue.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/schedule_op.hpp>
#include <ours/task/scheduler_config.hpp>
#include <ours/task/scheduler_types.hpp>
#include <ours/task/steal_budget.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/timer.hpp>

#include <array>
#include <atomic>
#include <utility> // std::to_underlying

#include <arch/spin_hint.hpp>
#include <gktl/canary.hpp>
#include <ustl/chrono/duration.hpp>
#include <ustl/function/function.hpp>
#include <ustl/option.hpp>

namespace sched_domain {
class SchedDomain;
} // namespace sched_domain

namespace ours::task {
template <typename Option = IrqSave>
class RunQueueGuard;

/// The root of one CPU's scheduling.
///
/// It owns the CPU's run queue lock and facts, ranks the disciplines, switches threads and moves
/// them between CPUs. What a discipline does with its own threads it asks of an `IScheduleOp`.
class Scheduler {
    using Self = Scheduler;

  public:
    /// Scheduling mode.
    // [[=derive(Debug)]]
    enum class Mode {
        Regular,
        Preempt,
        /// The caller gives the CPU up and stays runnable (IScheduleOp::yield_thread).
        Yield,
        /// The caller has stopped being runnable (park_thread()).
        Block,
    };

    /// Scheduler state
    // [[=derive(Debug)]]
    enum class State {
        Idling,
        Active,
        Count,
    };

    class Pi;
    /// Where threads should be (balancer.hpp).
    class Balancer;

    /// The scheduler of the calling CPU.
    ///
    /// Behavior: the same per-CPU slot as of(). The lookup neither locks the
    /// queue nor pins the caller.
    [[nodiscard]]
    static auto current() -> Scheduler &;

    /// The scheduler of |cpu|.
    ///
    /// Behavior: the same per-CPU slot as current(). The lookup neither locks
    /// the queue nor pins the caller.
    [[nodiscard]]
    static auto of(CpuNum cpu) -> Scheduler &;

    /// First thing a freshly spawned thread must do: the far end of the switch to it
    /// (switch_context()), and interrupts on.
    TA_NO_THREAD_SAFETY_ANALYSIS
    static auto trampoline_handoff() -> void;

    /// |target_cpu| pins the thread instead of selecting for it; see the note
    /// on Thread::spawn_etc(), which is where it comes from.
    static auto on_thread_init(Thread *thread, BaseProfile const &profile,
                               CpuNum target_cpu = INVALID_CPU_NUM) -> void;

    /// Adopts |thread|, the idle thread of |cpunum|, as the one already running on that CPU's
    /// scheduler.
    ///
    /// Behavior: a context switch writes the current thread, and a CPU that has not scheduled has
    /// made none, so it is written here. The thread also becomes the one this scheduler falls back
    /// to.
    ///
    /// Post:
    ///   - |thread| is pinned to |cpunum| and recorded as running there.
    static auto init_first_thread(Thread *thread, CpuNum cpunum) -> void;

    static auto on_thread_dead(Thread *thread) -> void;

    /// Takes a caller that has stopped being runnable off its CPU: every block comes through here.
    ///
    /// Behavior: returns when the thread has been woken and picked again, perhaps on another CPU.
    /// A Dead thread is not woken.
    ///
    /// Pre:
    ///   - |curr| is the caller, and has written itself Parked, Sleeping, Suspend or Dead.
    ///   - Interrupts and preemption are off.
    ///   - |curr| holds no chain lock and is in no transaction.
    static auto park_thread(Thread *curr) -> void;

    /// Makes |thread| ready and returns the CPU it was queued on.
    ///
    /// Behavior: waits until no CPU is on |thread|'s stack. The caller keeps the PI lock. Another
    /// CPU may take the thread from the selected queue before it runs.
    TA_REQUIRES(thread->get_pi_lock())
    static auto unpark_thread(Thread *thread, UnparkOptions = UnparkOptions::None) -> CpuNum;

    /// Makes each thread ready and requests rescheduling once for the batch.
    ///
    /// Behavior: takes and releases each thread's PI lock separately.
    static auto unpark_thread(Thread::UnparkList, UnparkOptions = UnparkOptions::None) -> void;

    /// Prompts |thread| to check pending signals before returning to user space.
    ///
    /// Behavior: sends an interrupt only if |thread| is running on another CPU.
    /// The run queue lock orders a queued thread's next dispatch after the signal update.
    ///
    /// Pre:
    /// - The caller holds |thread|'s PI lock, with preemption off.
    TA_REQUIRES(thread.get_pi_lock())
    static auto kick_thread(Thread &thread) -> void;

    /// Asks for a reschedule because this CPU's preemption deadline, the end of the running
    /// thread's slice, has passed.
    ///
    /// Behavior: the request is paid at the exit of the timer interrupt this is called from
    /// (TimerQueue::run_expired_timers()), where the pick sets the next deadline
    /// (set_slice_deadline()).
    static auto on_preemption_deadline() -> void;

    /// Installs |affinity| and moves |thread| off an excluded CPU if another can run it.
    ///
    /// Behavior: takes the thread's PI lock. A queued thread moves before return, a running
    /// one at its next reschedule, and a blocked one is placed when woken. A preemptible
    /// caller changing its own affinity moves before return.
    static auto set_cpu_affinity(Thread *thread, CpuMask const &affinity, CpuAffinity::Kind kind)
        -> void;

    /// The four ways a profile reaches the scheduler under priority inheritance. Each is called
    /// after its caller has written what changed -- a base profile, or the weight a node inherits
    /// -- into |target|, a thread whose PI lock it holds with interrupts and preemption off, and,
    /// if it is parked in a wait queue, the queue's lock too. Each works out |target|'s effective
    /// profile again and puts it where it now belongs (Pi::common()). For a weight alone they do
    /// the same; what follows the shared part is where a rule that depends on the cause goes.

    /// The base profile of |thread| was replaced.
    static auto thread_base_profile_changed(Thread &thread) -> void;

    /// The base profile of |upstream|, a thread whose weight reaches |target| down the
    /// inheritance chain, was replaced.
    template <typename Target>
    static auto upstream_thread_base_profile_changed(Thread const &upstream, Target &target)
        -> void;

    /// |upstream|, the node an edge was added at, lends its weight to |target|, a node down the
    /// chain from it.
    template <typename Upstream, typename Target>
    static auto join_node_to_pi_graph(Upstream const &upstream, Target &target) -> void;

    /// |upstream|, the node an edge was removed at, stops lending its weight to |target|, a node
    /// down the chain from it.
    template <typename Upstream, typename Target>
    static auto split_node_from_pi_graph(Upstream &upstream, Target &target) -> void;

    FORCE_INLINE
    static auto peek_active_mask() -> CpuMask {
        return STATES[usize(State::Active)].load(std::memory_order_relaxed);
    }

    /// The CPUs running their idle threads. A hint: one may have been given work since.
    FORCE_INLINE
    static auto peek_idle_mask() -> CpuMask {
        return STATES[usize(State::Idling)].load(std::memory_order_relaxed);
    }

    /// Marks this CPU as taking threads, or not.
    static auto set_active(bool on) -> void {
        auto &self = current();
        self.m_canary.verify<Self>();
        self.set_state(State::Active, on);
    }

    /// Stops this CPU taking threads and moves those that can run elsewhere.
    ///
    /// Behavior: the idle thread, running here with interrupts off, clears
    /// Active under the run queue lock, then walks the queue
    /// (for_each_waiting()) and moves each thread that may run on
    /// another active CPU. A thread that may run only here stays queued until
    /// the CPU is back. One that wakes once the CPU is out of the online mask has
    /// nowhere to go, and selection asserts.
    static auto deactivate() -> void;

    /// Marks this CPU Active again under its run queue lock.
    ///
    /// Pre:
    ///   - Called on this CPU, with interrupts off.
    static auto reactivate() -> void;

    /// Sets up the scheduler of |cpunum|, which need not be the CPU running this: the boot CPU does
    /// it for every possible CPU.
    INIT_CODE
    auto init(CpuNum cpunum) -> void;

    /// The number of runnable threads on this CPU, including the running thread but not the idler.
    ///
    /// Behavior: exact under this CPU's run queue lock. Without the lock this is a hint and
    /// may describe a different instant than load().
    [[nodiscard]]
    FORCE_INLINE
    auto num_runnable() const -> usize {
        return m_num_runnable.load(std::memory_order_relaxed);
    }

    /// The combined weight of the threads counted by num_runnable().
    ///
    /// Behavior: exact under this CPU's run queue lock, an independent hint without it.
    [[nodiscard]]
    FORCE_INLINE
    auto load() const -> Weight {
        return m_total_weight.load(std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto is_state_active() const -> bool {
        return STATES[usize(State::Active)].load(std::memory_order_relaxed).test(m_cpu.m_which_cpu);
    }

    /// This CPU's run queue lock.
    ///
    /// Behavior: TA_RETURN_CAPABILITY makes it one capability with `m_rqlock` to the analysis.
    TA_RETURN_CAPABILITY(m_rqlock) FORCE_INLINE auto get_lock() -> lockdep::Lock<sync::SpinLock> & {
        return m_rqlock;
    }

    /// The innermost scheduling domain of this CPU, or null when no peer CPU exists.
    [[nodiscard]]
    FORCE_INLINE
    auto sched_domain() const -> sched_domain::SchedDomain const * {
        return m_sched_domain;
    }

    /// The widest cache-sharing domain of this CPU, or null when no peer shares cache.
    [[nodiscard]]
    FORCE_INLINE
    auto llc_domain() const -> sched_domain::SchedDomain const * {
        return m_llc_domain;
    }

    /// Installs this CPU's scheduling topology roots before secondary CPUs start scheduling.
    ///
    /// Pre:
    ///   - Called once at InitLevel::Threading before secondary CPUs enter the scheduler.
    auto set_topology(sched_domain::SchedDomain const *leaf, sched_domain::SchedDomain const *llc)
        -> void {
        m_sched_domain = leaf;
        m_llc_domain = llc;
    }

    /// How much a pull may take from a source, by weight and by count.
    using PullBudget = task::PullBudget<Weight>;
    /// Asked of a pull's source, under its run queue lock, with its count and load as they are
    /// then. None takes nothing.
    using PullBudgetFor =
        ustl::function::Function<ustl::Option<PullBudget>(usize num_runnable, Weight load)>;

  private:
    friend class Thread::Current;
    template <typename>
    friend class RunQueueGuard;
    /// The tests' reading of a CPU's queue and placing of its threads, under its
    /// run queue lock (kernel/tests/scheduler_test_access.hpp).
    friend struct SchedulerTestAccess;

    static auto preempt(Thread *curr) -> void;
    static auto reschedule(Thread *curr) -> void;
    static auto yield_thread(Thread *curr) -> void;
    static auto yield_to_thread(Thread *curr, Thread *next) -> Status;

    static auto set_idling(bool on) -> void {
        auto &self = current();
        self.m_canary.verify<Self>();
        self.set_state(State::Idling, on);
    }

    /// The number of picks on |cpu| that have left the running thread where it was.
    [[nodiscard]]
    static auto num_kept(CpuNum cpu) -> u64;

    /// How many reschedules a change of profile has sent |cpu|
    /// (Scheduler::Pi::common()), for a test to see whether
    /// changes of the profiles of threads on |cpu| asked for any. Read while
    /// |cpu| may be counting.
    [[nodiscard]]
    static auto num_profile_reschedules(CpuNum cpu) -> u64;

    /// The thread a run queue entry belongs to, and a thread's entry, for
    /// SchedulerTestAccess, which is a friend of this class and not of Thread.
    static auto thread_of(SchedulerState &ctx) -> Thread * {
        return Thread::of(&ctx);
    }
    static auto state_of(Thread &thread) -> SchedulerState & {
        return thread.scheduler_state();
    }

    auto assert_thread_in_scheduler(Thread *thread) -> void;

    static auto reschedule_mask(CpuMask const &mask) -> void;

    /// Moves an excluded queued thread or requests a reschedule of its running CPU.
    TA_REQUIRES(thread->get_pi_lock())
    static auto enforce_affinity(Thread *thread) -> void;

    /// Whether |thread| may not stay on |cpu|: its hard affinity excludes it and includes an active
    /// CPU. A soft affinity is a preference and moves nothing.
    static auto is_misplaced(Thread &thread, CpuNum cpu) -> bool;

    /// Two ways to a run queue that need not be the running CPU's. The caller knows either the
    /// thread it wants to place or the one it wants to change where it is, and both answers can be
    /// out of date by the time a lock is held, so each checks under the lock and tries again.
    ///
    /// with_target_rq() calls |f| with the run queue of a CPU that takes |thread|, locked and with
    /// interrupts off, and answers that CPU: |first|, or, if that one has stopped taking threads
    /// (deactivate() clears Active under the same lock), another selection. A thread that no active
    /// CPU may run is taken where it was first put, and waits there.
    ///
    /// with_thread_rq() calls |f| the same way for the CPU |thread| is on, once no move of it is
    /// under way. The caller holds |thread|'s PI lock.
    ///
    /// |f| takes a RunQueueGuard &, whose scheduler() is that CPU's. The analysis does not follow a
    /// lock into a lambda, so an |f| that needs the lock starts with
    /// guard.scheduler().get_lock().assert_held().
    template <typename Option = IrqSave, typename F>
    static auto with_target_rq(Thread *thread, CpuNum first, F f) -> CpuNum;

    template <typename Option = sync::NoIrqSave, typename F>
    static auto with_thread_rq(Thread &thread, F f) -> void;

    /// Moves threads that wait in |source|'s queue to this one, as far as |budget_for| allows.
    ///
    /// Behavior: the budget is offered the weight of each thread that may move, in queue order:
    /// one that is ready, is not |source|'s next, is off every stack and may run here. No more than
    /// task::MAX_SCAN threads are looked at and task::MAX_BATCH taken. The threads
    /// leave |source| under its lock and join this queue under this one's, never both at once; if
    /// this CPU has stopped taking threads in between, they go to active CPUs. A CPU other than the
    /// caller's that gained threads is asked to reschedule.
    ///
    /// Returns:
    ///   - None: nothing was taken.
    ///   - Some: the number that joined this queue, 0 if they went elsewhere.
    TA_EXCLUDES(get_lock())
    [[nodiscard]]
    auto pull_queued(CpuNum source, PullBudgetFor const &budget_for) -> ustl::Option<usize>;

    /// Picks this CPU's next thread and switches to it, unless that is |curr|.
    ///
    /// Behavior: the run queue lock is taken here and let go of in switch_context(), so a caller
    /// that holds it deadlocks.
    ///
    /// Pre:
    ///   - Interrupts and preemption are off, and no chain lock transaction is active.
    ///   - |curr| is this CPU's running thread.
    TA_EXCLUDES(get_lock())
    auto reschedule_common(Thread *curr, Mode mode) -> void;

    /// Brings this CPU's clock to now and charges its running thread up to it. Once for each
    /// taking of the lock (RunQueueGuard), so that everything done under it sees one reading.
    TA_REQUIRES(get_lock())
    auto update_runtime() -> void;

    /// Drop the current scheduler's lock, and then switch context from |curr|'s to |next|'s.
    ///
    /// Behavior: no lock goes across the switch. |next| is kept from other CPUs by its on_cpu,
    /// which the pick set, and |curr| keeps its own until complete_context_switch() on the far
    /// side.
    ///
    /// The runqueue lock is held on entry -- reschedule_common() took it with a Guard and
    /// unguard()ed that Guard so it will not release -- and is released here.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto switch_context(Thread *curr, Thread *next) -> void;

    /// Until no CPU is on |thread|'s stack (SchedulerState::on_cpu()). Short: the rest of one
    /// switch, on a CPU that has interrupts off and takes no lock on the way.
    static auto wait_until_off_cpu(Thread &thread) -> void;

    /// On the thread switched to: the one switched from is off its stack.
    TA_NO_THREAD_SAFETY_ANALYSIS
    static auto complete_context_switch() -> void;

    /// The child that schedules |discipline|.
    ///
    /// Pre:
    ///   - |discipline| is implemented.
    TA_REQUIRES(get_lock())
    auto op_of(Discipline discipline) -> IScheduleOp &;

    /// Calls |visit| on every thread waiting on this CPU, the highest rank first, until it answers
    /// false. The running thread is not visited.
    template <typename Visit>
    TA_REQUIRES(get_lock())
    auto for_each_waiting(Visit &&visit) -> void;

    TA_REQUIRES(get_lock())
    auto enqueue_thread(Thread *thread, EnqueueOptions options) -> Status;

    TA_REQUIRES(get_lock())
    auto dequeue_thread(Thread *thread, DequeueOptions options) -> Status;

    /// Puts |thread| on this CPU's run queue and records that it is Queued here (Placement).
    ///
    /// Behavior: one that arrives Migrating is enqueued with EnqueueOptions::Migrated. Its state is
    /// the caller's to set, as place_woken_thread() makes it Ready first.
    TA_REQUIRES(get_lock())
    auto attach_thread(Thread *thread, EnqueueOptions options) -> void;

    /// Marks |thread| Migrating and removes it from this queue without delay.
    ///
    /// Post:
    ///   - |thread| is in no run queue, until attach_thread() queues it.
    TA_REQUIRES(get_lock())
    auto detach_thread(Thread *thread) -> void;

    /// Places |thread| on a validated destination and adds reschedule requests to |pending|.
    TA_REQUIRES(thread->get_pi_lock())
    static auto place_woken_thread(Thread *thread, UnparkOptions options, CpuMask &pending)
        -> CpuNum;

    /// Whether |thread|, which just came into this CPU's queue or had its weight changed here,
    /// makes this CPU pick again.
    ///
    /// Behavior: |old_weight| is none for one that came, woken or moved, and the weight it had for
    /// one reweighted, which may also be the running thread.
    ///
    /// Returns: true if the caller is to ask this CPU (reschedule_mask()) once the run queue lock
    /// is let go.
    TA_REQUIRES(get_lock())
    [[nodiscard]]
    auto evaluate_preempt(Thread &thread, ustl::Option<Weight> old_weight = {}) -> bool;

    /// The thread to run next on this CPU, from this CPU's queue alone.
    ///
    /// Behavior: changes nothing about who owns the CPU. A pending power transition of the CPU
    /// comes first, then a nominated thread, whose nomination is used up, then the disciplines in
    /// order of rank (DISCIPLINES_BY_RANK). Threads of other CPUs are not looked at:
    /// Balancer::steal_work() takes those before a pick.
    ///
    /// Returns:
    ///   - Never null: the idle thread when nothing else is runnable, and for the transition.
    TA_REQUIRES(get_lock())
    auto pick_next_thread(Thread *curr, bool is_blocking) -> Thread *;

    /// Picks the next thread and, when it is not |curr|, hands the CPU over to it: |curr| is put
    /// back and the next one taken up.
    ///
    /// Behavior: |curr| picked again while it runs stays as it is, and its slice is asked for again
    /// (set_slice_deadline()); neither put_prev_thread() nor set_next_thread() is called, so a
    /// discipline's update_thread() starts another slice for one that has spent its own. A |mode|
    /// of Yield is the exception and runs both.
    ///
    /// Returns:
    ///   - The thread to run, |curr| among them.
    TA_REQUIRES(get_lock())
    auto prepare_next_thread(Thread *curr, Mode mode) -> Thread *;

    /// Sets this CPU's preemption deadline to the end of |thread|'s slice, and none for the idle
    /// thread.
    TA_REQUIRES(get_lock())
    auto set_slice_deadline(Thread *thread) -> void;

    TA_REQUIRES(get_lock())
    auto set_preemption_deadline(SchedDuration delta) -> void;

    TA_REQUIRES(get_lock())
    auto clear_preemption_deadline() -> void;

    TA_REQUIRES(get_lock())
    auto account_enqueue(Weight weight) -> void;

    TA_REQUIRES(get_lock())
    auto account_dequeue(Weight weight) -> void;

    /// Finishes moves deferred until the previous thread is off its stack.
    TA_EXCLUDES(m_migrating_threads_lock)
    auto drain_migrations() -> void;

    /// Selects and locks a destination after the source lock has been released.
    static auto finish_migration(Thread *thread, CpuMask &pending) -> void;

    /// The CPUs to interrupt now that |thread| has come to this CPU's queue: this one if it is to
    /// pick again (evaluate_preempt()), and an idle one that could take the thread left waiting
    /// (Balancer::idle_cpu_for()), other than those in |pending|.
    ///
    /// Behavior: the thread left waiting is taken to be the running one when it gives way, and
    /// |thread| when it does not. The caller asks (reschedule_mask()) once the run queue lock is
    /// let go.
    TA_REQUIRES(get_lock())
    [[nodiscard]]
    auto reschedule_targets(Thread &thread, CpuMask const &pending) -> CpuMask;

    /// Sets this CPU's bit in STATES[state] to |on|.
    ///
    /// Behavior: every CPU writes its own bit of one shared word, so no run queue lock protects it
    /// and the write is an atomic read-modify-write. deactivate() and reactivate() hold this CPU's
    /// run queue lock around Active for with_target_rq(), which reads it under that lock.
    auto set_state(State state, bool on) -> void;

    TA_REQUIRES(get_lock())
    auto put_prev_thread(Thread *thread, bool is_blocking) -> void;

    TA_REQUIRES(get_lock())
    auto set_next_thread(Thread *thread) -> void;

    static_assert(std::to_underlying(Discipline::Normal) == 0, "m_ops starts with Normal's child");
    static constexpr auto NUM_DISCIPLINES = std::to_underlying(Discipline::Count);

    gktl::Canary m_canary{this};

    /// Held with interrupts off by every holder because timer interrupt handlers also wake threads.
    lockdep::Lock<sync::SpinLock> m_rqlock{lockdep::lock_class<struct RunQueueLock>()};

    // Written under m_rqlock, and by init() and init_first_thread() before the CPU schedules. No
    // TA_GUARDED: the CPU it describes reads current() with interrupts off and no lock.
    CpuSlot m_cpu;

    FairScheduler m_fair TA_GUARDED(m_rqlock){m_cpu};

    /// The children by Discipline, none for one that is not implemented.
    std::array<ustl::Option<IScheduleOp &>, NUM_DISCIPLINES> m_ops TA_GUARDED(m_rqlock){
        ustl::some_ref<IScheduleOp>(m_fair)};

    // The run queue lock serializes writers. Unlocked readers (Balancer) need independent hints.
    std::atomic<Weight> m_total_weight{};
    std::atomic<usize> m_num_runnable{};
    static_assert(decltype(m_total_weight)::is_always_lock_free);
    static_assert(decltype(m_num_runnable)::is_always_lock_free);

    Thread *m_prev_thread;
    usize m_num_switches;

    Thread *m_idle_thread;
    sched_domain::SchedDomain const *m_sched_domain = nullptr;
    sched_domain::SchedDomain const *m_llc_domain = nullptr;

    /// Held with interrupts off, like m_rqlock. Guards running threads that left this CPU and wait
    /// until switch_context() switches off their stacks before drain_migrations() re-places them.
    lockdep::Lock<sync::SpinLock> m_migrating_threads_lock{
        lockdep::lock_class<struct MigratingThreadsLock>()};
    Thread::MigratingList m_migrating_threads;

    static constexpr auto NUM_STATE = std::to_underlying(State::Count);
    static inline std::array<std::atomic<CpuMask>, NUM_STATE> STATES{};
};

[[nodiscard]]
FORCE_INLINE
inline auto Scheduler::current() -> Scheduler & {
    return mm::CpuLocal::Current<Scheduler>::get();
}

[[nodiscard]]
FORCE_INLINE
inline auto Scheduler::of(CpuNum cpu) -> Scheduler & {
    return mm::CpuLocal::Current<Scheduler>::get(cpu);
}

/// One change to a run queue: holds its lock, and charges its running thread on taking it.
///
/// Every change to what a run queue holds or to its order is made under one of these, so the
/// running thread is charged for what it ran before anything moves.
template <typename Option>
class TA_SCOPED_CAPABILITY RunQueueGuard {
  public:
    TA_NO_THREAD_SAFETY_ANALYSIS
    explicit RunQueueGuard(Scheduler &scheduler) TA_ACQUIRE(scheduler.get_lock())
        : m_scheduler(scheduler), m_guard{scheduler.get_lock()} {
        scheduler.update_runtime();
    }

    TA_RELEASE() ~RunQueueGuard() {}

    [[nodiscard]]
    auto scheduler() const -> Scheduler & {
        return m_scheduler;
    }

    /// Gives up the lock to whoever releases it in this guard's stead, as Guard::unguard().
    TA_RELEASE() TA_NO_THREAD_SAFETY_ANALYSIS auto unguard() -> void {
        m_guard.unguard();
    }

  private:
    USTL_NO_MOVEABLE_AND_COPYABLE(RunQueueGuard);

    Scheduler &m_scheduler;
    Guard<sync::SpinLock, Option> m_guard;
};

RunQueueGuard(Scheduler &) -> RunQueueGuard<IrqSave>;

FORCE_INLINE
inline auto Scheduler::op_of(Discipline const discipline) -> IScheduleOp & {
    auto const op = m_ops[std::to_underlying(discipline)];
    DEBUG_ASSERT(op, "No scheduler for discipline[{}]", std::to_underlying(discipline));
    return *op;
}

template <typename Visit>
auto Scheduler::for_each_waiting(Visit &&visit) -> void {
    bool more = true;
    for (auto const discipline: DISCIPLINES_BY_RANK) {
        if (auto const op = m_ops[std::to_underlying(discipline)]; op && more) {
            // Two references, so that it fits a Function however much |visit| captures.
            op->for_each_thread([&visit, &more](Thread &thread) -> bool {
                more = visit(thread);
                return more;
            });
        }
    }
}

template <typename Option, typename F>
auto Scheduler::with_thread_rq(Thread &thread, F f) -> void {
    auto &state = thread.scheduler_state();
    for (;;) {
        auto const cpu = state.curr_cpu();
        auto &self = of(cpu);
        {
            RunQueueGuard<Option> guard{self};
            // A thread that is Migrating is on no queue and still names the CPU it left. That
            // window is the two locks of a move, which no thread waits for while it is in it.
            auto const at = state.placement();
            if (at.cpu == cpu && at.state != Placement::State::Migrating) {
                f(guard);
                return;
            }
        }
        arch::spin_hint();
    }
}

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULER_HPP
