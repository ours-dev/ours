/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_HPP
#define OURS_TASK_SCHEDULER_HPP 1

#include <ours/lockdep.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/platform/timer.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/rr.hpp>
#include <ours/task/run_queue.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler_config.hpp>
#include <ours/task/scheduler_types.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/timer.hpp>

#include <array>
#include <atomic>
#include <utility> // std::to_underlying

#include <arch/spin_hint.hpp>
#include <gktl/canary.hpp>
#include <ustl/chrono/duration.hpp>
#include <ustl/dyn.hpp>
#include <ustl/function/function.hpp>
#include <ustl/option.hpp>

namespace sched_domain {
template <typename Load>
class PullBudget;
} // namespace sched_domain

namespace ours::task {
#if SCHED_NORMAL_DISCIPLINE_FAIR
/// The reference to the Fair discipline, made in fair.cpp where the class is
/// complete.
auto fair_schedule() -> ustl::Ref<Schedule>;
#endif

class RunQueueGuard;

/// The core scheduler per cpu.
class Scheduler {
    using Self = Scheduler;

  public:
    /// Scheduling mode.
    // [[=derive(Debug)]]
    enum class Mode {
        Idle,
        Regular,
        Preempt,
        /// The caller gives the CPU up and stays runnable (Schedule's yield_thread).
        Yield,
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

    /// Adopts |thread| as the one already running on |cpunum|'s scheduler.
    ///
    /// A scheduler's notion of "the current thread" is only ever written by a
    /// context switch, so the thread a CPU is executing *before* its first
    /// switch -- the boot context on the BSP, each CPU's idler once
    /// task::init() has built it -- has to be installed by hand, or
    /// m_run_queue.m_curr_thread stays null until something dereferences it.
    /// This pins the thread to its CPU, binds it to its discipline and makes
    /// it the run queue's current thread.
    static auto init_first_thread(Thread *thread, CpuNum cpunum) -> void;

    static auto on_thread_dead(Thread *thread) -> void;

    /// Gives up the CPU for |curr|, which is already blocked.
    TA_REQUIRES(curr->get_pi_lock())
    static auto park_thread(Thread *curr) -> void;

    /// Makes |thread| ready and returns the CPU it was queued on.
    ///
    /// Behavior: the caller keeps the PI lock. Another CPU may take the thread
    /// from the selected queue before it runs.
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
    /// -- into |target|, whose lock it holds: a thread's PI lock (with interrupts and preemption
    /// off, and, for a thread parked in a wait queue, the queue's lock too), or a queue's own.
    /// Each works out |target|'s effective profile again and puts it where it now belongs
    /// (Pi::common()). For a weight alone they do the same; what follows the shared part is
    /// where a rule that depends on the cause goes.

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
    /// (RunQueue::for_each_thread()) and moves each thread that may run on
    /// another active CPU. A thread that may run only here stays queued until
    /// the CPU is back. A wake while Active is clear has nowhere to go, and
    /// selection asserts.
    static auto deactivate() -> void;

    /// Marks this CPU Active again under its run queue lock.
    ///
    /// Pre:
    ///   - Called on this CPU, with interrupts off.
    static auto reactivate() -> void;

    /// |cpunum| is the CPU this scheduler belongs to, which is not the CPU
    /// running this; see the definition for why it cannot be Cpu::id().
    INIT_CODE
    auto init(CpuNum cpunum) -> void;

    /// The number of runnable threads on this CPU, including the running thread but not the idler.
    ///
    /// Behavior: exact under this CPU's run queue lock. Without the lock this is a hint and
    /// may describe a different instant than load().
    [[nodiscard]]
    FORCE_INLINE
    auto num_runnable() const -> usize {
        return m_run_queue.num_runnable();
    }

    /// The combined weight of the threads counted by num_runnable().
    ///
    /// Behavior: exact under this CPU's run queue lock, an independent hint without it.
    [[nodiscard]]
    FORCE_INLINE
    auto load() const -> Weight {
        return m_run_queue.total_weight();
    }

    FORCE_INLINE
    auto is_state_active() const -> bool {
        return STATES[usize(State::Active)]
            .load(std::memory_order_relaxed)
            .test(m_run_queue.m_which_cpu);
    }

    /// TA_RETURN_CAPABILITY makes `get_lock()` and `m_run_queue.m_rqlock` one
    /// capability to the analysis. Both spellings are in use: Scheduler's own
    /// methods say `TA_REQUIRES(get_lock())`, a discipline's entry points say
    /// `TA_REQUIRES(rq.rqlock)`, and enqueue_thread() calls the latter
    /// while holding the former.
    TA_RETURN_CAPABILITY(m_run_queue.m_rqlock)
    FORCE_INLINE auto get_lock() -> lockdep::Lock<sync::SpinLock> & {
        return m_run_queue.m_rqlock;
    }

    /// How much a pull may take from a source, by weight and by count.
    using PullBudget = sched_domain::PullBudget<Weight>;
    /// Asked of a pull's source, under its run queue lock, with its count and load as they are
    /// then. None takes nothing.
    using PullBudgetFor =
        ustl::function::Function<ustl::Option<PullBudget>(usize num_runnable, Weight load)>;

  private:
    friend class Thread::Current;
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

    /// The two ways to a run queue that need not be the running CPU's. A caller knows either the
    /// thread it wants to place or the one it wants to change where it is, and both answers can be
    /// out of date by the time a lock is held, so each checks under the lock and tries again.
    ///
    /// with_target_rq() calls |f| with the scheduler of a CPU that takes |thread|, its run queue lock
    /// held and interrupts off, and answers that CPU: |first|, or, if that one has stopped taking
    /// threads (deactivate() clears Active under the same lock), another selection. A thread that
    /// no active CPU may run is taken where it was first put, and waits there.
    ///
    /// with_thread_rq() does the same for the CPU |thread| is on, once no move of it is under way. The
    /// caller holds |thread|'s PI lock.
    ///
    /// |f| takes a RunQueueGuard &. The analysis does not follow a lock into a lambda, so |f| starts
    /// with m_run_queue.m_rqlock.assert_held().
    template <typename F>
    static auto with_target_rq(Thread *thread, CpuNum first, F f) -> CpuNum;

    template <typename F>
    static auto with_thread_rq(Thread &thread, F f) -> void;

    /// Moves threads that wait in |source|'s queue to this one, as far as |budget_for| allows.
    ///
    /// Behavior: the budget is offered the weight of each thread that may move, in queue order:
    /// one that is ready, is not |source|'s next, is off every stack and may run here. No more than
    /// sched_domain::MAX_SCAN threads are looked at and sched_domain::MAX_BATCH taken. The threads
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

    /// The core internal scheduling routine. Regardless whether IRQ and preemption was either
    /// disabled or not, it mainly do the following things about scheduling behaviour itself:
    ///     1) Acquires the lock of runqueue.
    ///     2) Pick next ready thread.
    ///     3) Drop the lock held itself.
    ///     4) Switch to the thread selected.
    ///
    /// Assumptions:
    ///     1) Local interrupts was disabled.
    ///     2) Preemption was disabled.
    ///     3) A |curr| that blocks, its state no longer Running, is held under its PI lock by the
    ///        caller. A running one, preempted or yielding, is not: no lock of its own is taken.
    ///
    /// The caller must *not* hold this scheduler's runqueue lock,
    /// because step 1 takes it here and step 3 hands it to switch_context().
    /// This used to read TA_REQUIRE(get_lock()), the exact opposite of step 1,
    /// and that inverted contract is what let yield_thread() call in
    /// with the runqueue lock already held -- a self-deadlock on a
    /// non-reentrant SpinLock that the analysis could not report while it
    /// was being told the lock was supposed to be held.
    TA_EXCLUDES(get_lock())
    auto reschedule_common(Thread *curr, Mode mode) -> void;

    /// Brings this CPU's clock to now and charges its running thread up to it. Once for each
    /// taking of the lock (RunQueueGuard), so that everything done under it sees one reading.
    TA_REQUIRES(get_lock())
    auto update_runtime() -> void;

    /// Drop the current scheduler's lock, and then switch context from |curr|'s to |next|'s.
    ///
    /// Behavior: no PI lock goes across the switch. |next| is kept from other CPUs by its on_cpu,
    /// which the pick set, and |curr| keeps its own until complete_context_switch() on the far
    /// side. A blocking |curr|'s PI lock (|holds_pi_lock|) is let go of before the switch and
    /// taken again when it runs, so that its caller has it on both sides.
    ///
    /// The runqueue lock is held on entry -- reschedule_common() took it with a Guard and
    /// unguard()ed that Guard so it will not release -- and is released here.
    TA_NO_THREAD_SAFETY_ANALYSIS
    auto switch_context(Thread *curr, Thread *next, bool holds_pi_lock) -> void;

    /// Until no CPU is on |thread|'s stack (SchedulerState::on_cpu()). Short: the rest of one
    /// switch, on a CPU that has interrupts off and takes no lock on the way.
    static auto wait_until_off_cpu(Thread &thread) -> void;

    /// On the thread switched to: the one switched from is off its stack.
    TA_NO_THREAD_SAFETY_ANALYSIS
    static auto complete_context_switch() -> void;

    TA_REQUIRES(get_lock())
    auto enqueue_thread(Thread *thread, EnqueueOptions options) -> Status;

    TA_REQUIRES(get_lock())
    auto dequeue_thread(Thread *thread, DequeueOptions options) -> Status;

    /// Enqueues a runnable thread and publishes its new CPU.
    TA_REQUIRES(get_lock())
    auto activate_thread(Thread *thread, EnqueueOptions options) -> void;

    /// Marks |thread| Migrating and removes it from this queue without delay.
    TA_REQUIRES(get_lock())
    auto deactivate_thread(Thread *thread) -> void;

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

    /// Which thread should run next on this CPU. Pure selection: it reads the
    /// run queues and answers, and changes nothing about who owns the CPU.
    ///
    /// Under multi-processor environment it will attempt to steal a task from
    /// other remote CPUs. It never returns null -- the idle thread is the
    /// answer when nothing else is runnable.
    TA_REQUIRES(get_lock())
    auto pick_next_thread(Thread *curr) -> Thread *;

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
    auto evaluate_next_thread(Thread *curr, Mode mode) -> Thread *;

    /// Sets this CPU's preemption deadline to the end of |thread|'s slice, and none for the idle
    /// thread.
    TA_REQUIRES(get_lock())
    auto set_slice_deadline(Thread *thread) -> void;

    /// Finishes moves deferred until the previous thread is off its stack.
    TA_EXCLUDES(m_run_queue.m_migrating_threads_lock)
    auto drain_pending_migrations() -> void;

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

    /// Flips this CPU's bit in STATES[state]. Lock-free: STATES is global
    /// and every CPU updates its own bit in the same word, so this CPU's
    /// runqueue lock could never have protected it -- the TA_REQUIRES(get_lock())
    /// it used to carry promised an exclusion that did not exist, and made
    /// set_active() take the lock for nothing.
    auto set_state(State state, bool on) -> void;

    TA_REQUIRES(get_lock())
    auto put_prev_thread(Thread *thread) -> void;

    TA_REQUIRES(get_lock())
    auto set_next_thread(Thread *thread) -> void;

    gktl::Canary m_canary{this};
    RunQueue m_run_queue;
    usize m_num_switches;

    Thread *m_idle_thread;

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
/// Every taking of a run queue lock that changes what the queue holds or how it is ordered is one
/// of these, so the running thread is charged for what it ran before anything moves.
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
    Guard<sync::SpinLock, IrqSave> m_guard;
};

template <typename F>
auto Scheduler::with_thread_rq(Thread &thread, F f) -> void {
    auto &state = thread.scheduler_state();
    for (;;) {
        auto const cpu = state.curr_cpu();
        auto &self = of(cpu);
        {
            RunQueueGuard guard{self};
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
