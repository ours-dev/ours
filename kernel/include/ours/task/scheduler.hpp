/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_HPP
#define OURS_TASK_SCHEDULER_HPP 1

#include <ours/lockdep.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/platform/timer.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/count_log.hpp>
#include <ours/task/deadline.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler_config.hpp>
#include <ours/task/scheduler_types.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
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
/// Owns the CPU's run queue lock, monotonic queue clock, running/idle thread slots, topology
/// roots, and cross-CPU migration locks, dispatching discipline-local queue and balancing policy
/// to `ISchedule` children in `DISCIPLINES_BY_RANK` order.
class Scheduler {
    using Self = Scheduler;

  public:
    /// Scheduling mode.
    // [[=derive(Debug)]]
    enum class Mode {
        Regular,
        Preempt,
        /// The caller gives the CPU up and stays runnable (ISchedule::yield_thread).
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

    /// A watch on one CPU's thread count. While it lives, every change of num_runnable() goes into
    /// the CountLog it was made with, except a thread being taken off and put back to apply a new
    /// profile.
    class CountWatch {
      public:
        CountWatch(CountWatch &&other) noexcept
            : m_scheduler(std::exchange(other.m_scheduler, nullptr)) {}
        CountWatch(CountWatch const &) = delete;
        auto operator=(CountWatch const &) -> CountWatch & = delete;
        auto operator=(CountWatch &&) -> CountWatch & = delete;
        ~CountWatch();

      private:
        friend class Scheduler;

        explicit CountWatch(Scheduler &scheduler) : m_scheduler(&scheduler) {}

        /// Null once the watch has been moved from.
        Scheduler *m_scheduler;
    };

    /// Watches this CPU's thread count, beginning |log| anew with the count it holds.
    ///
    /// Returns:
    ///   - The watch: |log| is being written.
    ///   - NONE: the CPU is already watched, and |log| is as it was.
    ///
    /// Pre:
    ///   - |log| outlives the watch.
    ///   - Nothing reads |log| until the watch has ended.
    [[nodiscard]]
    TA_EXCLUDES(get_lock()) auto watch_count(CountLog &log) -> ustl::Option<CountWatch>;

    /// A thread that waits on a CPU's queue, copied out: the thread is the queue's to read only
    /// while its lock is held.
    struct Waiter {
        Thread::Name name;
        /// The CPU's thread count, the running one included.
        usize num_runnable;
    };

    /// A thread that waits on this CPU and that |thief| may run: what a pull asks of a victim,
    /// without the pull.
    ///
    /// Behavior: Fair threads only, and no more than MAX_SCAN of them are looked at, so one further
    /// back is not seen.
    ///
    /// Returns:
    ///   - The thread and this CPU's count, as they were at one moment.
    ///   - NONE: none of those looked at may move to |thief|, or this CPU is not active.
    [[nodiscard]]
    TA_EXCLUDES(get_lock()) auto waiter_for(CpuNum thief) -> ustl::Option<Waiter>;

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

    /// Completes the incoming half of the first context switch into a freshly spawned thread and
    /// enables local interrupts.
    TA_NO_THREAD_SAFETY_ANALYSIS
    static auto trampoline_handoff() -> void;

    /// Initializes affinity, selects an initial CPU unless |target_cpu| pins |thread|, and invokes
    /// the discipline's spawn hook.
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

    /// Notifies |thread|'s discipline that |thread| is permanently off every CPU and queue prior
    /// to destruction.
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

    /// Requests a reschedule when this CPU's armed preemption timer fires.
    ///
    /// Behavior: sets the local pending reschedule bit, paid on exit from the timer interrupt
    /// (`TimerQueue::run_expired_timers()`), where the pick arms the next event deadline.
    static auto on_preemption_deadline() -> void;

    /// Installs |affinity| and moves |thread| off an excluded CPU if another can run it.
    ///
    /// Behavior: takes the thread's PI lock. A queued thread moves before return, a running
    /// one at its next reschedule, and a blocked one is placed when woken. A preemptible
    /// caller changing its own affinity moves before return.
    static auto set_cpu_affinity(Thread *thread, CpuMask const &affinity, CpuAffinity::Kind kind)
        -> void;

    /// Recomputes |thread|'s effective profile and queue placement after its base profile changed.
    static auto thread_base_profile_changed(Thread &thread) -> void;

    /// Recomputes |target|'s effective profile after |upstream|'s base profile changed along a PI
    /// chain.
    template <typename Target>
    static auto upstream_thread_base_profile_changed(Thread const &upstream, Target &target)
        -> void;

    /// Propagates |upstream|'s inherited profile across a newly added PI edge into |target|.
    template <typename Upstream, typename Target>
    static auto join_node_to_pi_graph(Upstream const &upstream, Target &target) -> void;

    /// Withdraws |upstream|'s inherited profile across a removed PI edge from |target|.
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
    /// Behavior: the idle thread, running here with interrupts off, clears Active and notifies
    /// disciplines under the run queue lock, then walks waiting queues (`for_each_waiting()`) and
    /// migrates each thread that can run on another active CPU.
    static auto deactivate() -> void;

    /// Marks this CPU Active again and notifies disciplines under its run queue lock.
    ///
    /// Pre:
    ///   - Called on this CPU, with interrupts off.
    static auto reactivate() -> void;

    /// The number of balance looks executed on behalf of |cpu|.
    [[nodiscard]]
    static auto num_steal_looks(CpuNum cpu) -> u64;

    /// The total number of waiting threads pulled onto |cpu| during balance passes.
    [[nodiscard]]
    static auto num_steals(CpuNum cpu) -> u64;

    /// Cumulative nanoseconds spent executing balance looks for |cpu|.
    [[nodiscard]]
    static auto steal_nanoseconds(CpuNum cpu) -> u64;

    /// Nanoseconds spent in the single longest balance look for |cpu|.
    [[nodiscard]]
    static auto longest_steal_nanoseconds(CpuNum cpu) -> u64;

    /// Sets up the scheduler of |cpunum|, which need not be the CPU running this: the boot CPU does
    /// it for every possible CPU.
    INIT_CODE
    auto init(CpuNum cpunum) -> void;

    /// Runs a cross-CPU balance pass across online peer CPUs in rank order under |mode|.
    ///
    /// Returns:
    ///   - The number of waiting threads pulled onto this CPU.
    TA_EXCLUDES(get_lock())
    [[nodiscard]]
    auto balance(BalanceMode mode) -> usize;

    /// Runs a cross-CPU balance pass restricted to |victims| in rank order under |mode|.
    ///
    /// Returns:
    ///   - The number of waiting threads pulled onto this CPU.
    TA_EXCLUDES(get_lock())
    [[nodiscard]]
    auto balance(BalanceMode mode, CpuMask const &victims) -> usize;

    /// The number of runnable threads on this CPU across all disciplines, excluding the idler.
    ///
    /// Behavior: exact under this CPU's run queue lock, and a relaxed hint when read unlocked.
    [[nodiscard]]
    FORCE_INLINE
    auto num_runnable() const -> usize {
        return m_num_runnable.load(std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto is_state_active() const -> bool {
        return STATES[usize(State::Active)].load(std::memory_order_relaxed).test(m_which_cpu);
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

  private:
    friend class DeadlineScheduler;
    friend class ISchedule::Puller;
    friend class Thread::Current;
    template <typename>
    friend class RunQueueGuard;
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

    [[nodiscard]]
    static auto num_kept(CpuNum cpu) -> u64;

    [[nodiscard]]
    static auto num_profile_reschedules(CpuNum cpu) -> u64;

    static auto thread_of(SchedulerState &ctx) -> Thread * {
        return Thread::of(&ctx);
    }
    static auto state_of(Thread &thread) -> SchedulerState & {
        return thread.scheduler_state();
    }

    [[nodiscard]]
    static auto select_cpu_for(Thread &thread, UnparkOptions options) -> CpuNum;

    auto assert_thread_in_scheduler(Thread *thread) -> void;

    static auto reschedule_mask(CpuMask const &mask) -> void;

    TA_REQUIRES(thread->get_pi_lock())
    static auto enforce_affinity(Thread *thread) -> void;

    static auto is_misplaced(Thread &thread, CpuNum cpu) -> bool;

    template <typename Option = IrqSave, typename F>
    static auto with_target_rq(Thread *thread, CpuNum first, F f) -> CpuNum;

    template <typename Option = sync::NoIrqSave, typename F>
    static auto with_thread_rq(Thread &thread, F f) -> void;

    TA_EXCLUDES(get_lock())
    auto reschedule_common(Thread *curr, Mode mode) -> void;

    TA_REQUIRES(get_lock()) FORCE_INLINE auto update_clock() -> SchedTime {
        auto const reading = to_sched_time(time::SteadyClock::now());
        if (reading > m_clock) {
            m_clock = reading;
        }
        return m_clock;
    }

    TA_REQUIRES(get_lock())
    [[nodiscard]]
    FORCE_INLINE
    auto charge_current() -> SchedDuration {
        auto const elapsed = m_clock - m_curr_started_time;
        if (elapsed <= SchedDuration{0}) [[unlikely]] {
            return SchedDuration{0};
        }
        m_curr_started_time = m_clock;
        return elapsed;
    }

    TA_REQUIRES(m_rqlock)
    [[nodiscard]]
    FORCE_INLINE
    auto is_current_charged() const -> bool {
        return m_curr_started_time == m_clock;
    }

    TA_REQUIRES(get_lock())
    auto update_runtime() -> void;

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto switch_context(Thread *curr, Thread *next) -> void;

    static auto wait_until_off_cpu(Thread &thread) -> void;

    TA_NO_THREAD_SAFETY_ANALYSIS
    static auto complete_context_switch() -> void;

    TA_REQUIRES(get_lock())
    auto schedule_of(Discipline discipline) -> ISchedule &;

    auto schedule_unlocked(Discipline discipline) -> ISchedule &;

    template <typename Visit>
    TA_REQUIRES(get_lock())
    auto for_each_waiting(Visit &&visit) -> void;

    TA_REQUIRES(get_lock())
    auto enqueue_thread(Thread *thread, EnqueueOptions options) -> void;

    TA_REQUIRES(get_lock())
    [[nodiscard]]
    auto dequeue_thread(Thread *thread, DequeueOptions options) -> bool;

    TA_REQUIRES(get_lock())
    auto attach_thread(Thread *thread, EnqueueOptions options) -> void;

    TA_REQUIRES(get_lock())
    auto detach_thread(Thread *thread) -> void;

    TA_REQUIRES(thread->get_pi_lock())
    static auto place_woken_thread(Thread *thread, UnparkOptions options, CpuMask &pending)
        -> CpuNum;

    TA_REQUIRES(get_lock())
    [[nodiscard]]
    auto check_unpark_preempt(Thread &thread) -> bool;

    TA_REQUIRES(get_lock())
    [[nodiscard]]
    auto check_profile_preempt(Thread &thread, EffectiveProfile const &old_ep) -> bool;

    TA_REQUIRES(get_lock())
    auto pick_next_thread(Thread *curr, bool is_blocking) -> Thread *;

    TA_REQUIRES(get_lock())
    auto prepare_next_thread(Thread *curr, Mode mode) -> Thread *;

    TA_REQUIRES(get_lock())
    auto arm_preemption_deadline(Thread const *next) -> void;

    TA_REQUIRES(get_lock())
    auto account_enqueue(EnqueueOptions options) -> void;

    TA_REQUIRES(get_lock())
    auto account_dequeue(DequeueOptions options) -> void;

    TA_REQUIRES(get_lock())
    auto log_count() -> void;

    /// Whether |queued| may be moved to |thief|, one of the CPUs of |active|.
    ///
    /// Pre:
    ///   - The caller holds the lock of the run queue |queued| is on.
    static auto is_movable(Thread const &queued, CpuNum thief, CpuMask const &active) -> bool;

    TA_EXCLUDES(m_migrating_threads_lock)
    auto drain_migrations() -> void;

    static auto finish_migration(Thread *thread, CpuMask &pending) -> void;

    auto set_state(State state, bool on) -> void;

    TA_REQUIRES(get_lock())
    auto put_prev_thread(Thread *thread, bool is_blocking) -> void;

    TA_REQUIRES(get_lock())
    auto set_next_thread(Thread *thread) -> void;

    static_assert(std::to_underlying(Discipline::Normal) == 0 &&
                      std::to_underlying(Discipline::Deadline) == 1,
                  "m_schedules order matches Discipline enumerators");
    static constexpr auto NUM_DISCIPLINES = std::to_underlying(Discipline::Count);

    gktl::Canary m_canary{this};

    /// Held with interrupts off by every holder because timer interrupt handlers also wake threads.
    lockdep::Lock<sync::SpinLock> m_rqlock{lockdep::lock_class<struct RunQueueLock>()};

    CpuNum m_which_cpu{};
    SchedTime m_clock TA_GUARDED(m_rqlock){};
    SchedTime m_curr_started_time TA_GUARDED(m_rqlock){};

    // Written under m_rqlock, and by init_first_thread() before the CPU schedules. No TA_GUARDED:
    // the owning CPU asserts against m_curr_thread with interrupts off prior to taking m_rqlock.
    Thread *m_curr_thread = nullptr;

    FairScheduler m_fair{};
    DeadlineScheduler m_deadline{};

    /// Per-discipline schedule table indexed by `Discipline`.
    std::array<ISchedule *, NUM_DISCIPLINES> m_schedules{&m_fair, &m_deadline};

    std::atomic<usize> m_num_runnable{};
    static_assert(decltype(m_num_runnable)::is_always_lock_free);

    /// The log of the watch on this CPU, or null when nothing watches it.
    CountLog *m_count_log TA_GUARDED(m_rqlock) = nullptr;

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

/// Scoped run-queue lock holder that advances the CPU clock and charges the running thread on
/// entry so every operation under the lock observes a single instant.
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

    /// Transfers lock ownership to a caller that releases it manually across a context switch.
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
inline auto Scheduler::schedule_of(Discipline const discipline) -> ISchedule & {
    auto *const schedule = m_schedules[std::to_underlying(discipline)];
    DEBUG_ASSERT(schedule != nullptr, "No scheduler for discipline[{}]",
                 std::to_underlying(discipline));
    return *schedule;
}

FORCE_INLINE
inline auto Scheduler::schedule_unlocked(Discipline const discipline) -> ISchedule & {
    auto *const schedule = m_schedules[std::to_underlying(discipline)];
    DEBUG_ASSERT(schedule != nullptr, "No scheduler for discipline[{}]",
                 std::to_underlying(discipline));
    return *schedule;
}

template <typename Visit>
auto Scheduler::for_each_waiting(Visit &&visit) -> void {
    bool more = true;
    for (auto const discipline: DISCIPLINES_BY_RANK) {
        if (auto *const schedule = m_schedules[std::to_underlying(discipline)];
            schedule != nullptr && more) {
            schedule->for_each_waiting([&visit, &more](Thread &thread) -> bool {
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
            // A Migrating thread sits between two run queue locks and still names the source CPU;
            // spin with the lock dropped until attach_thread() lands it.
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
