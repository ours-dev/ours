/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_HPP
#define OURS_TASK_SCHEDULER_HPP 1

#include <ours/cpu.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/platform/timer.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/deadline.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler_common.hpp>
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

namespace sched_checker {
class CountLog;
} // namespace sched_checker

namespace sched_domain {
class SchedDomain;
} // namespace sched_domain

namespace ours::task {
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
    TA_EXCLUDES(get_lock()) auto watch_count(sched_checker::CountLog &log)
        -> ustl::Option<CountWatch>;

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

    /// Tells |thread|'s discipline that |thread| is about to be destroyed.
    ///
    /// Behavior: spins until the last switch away from |thread| is over.
    ///
    /// Pre:
    ///   - |thread| is Dead, and is not the caller.
    ///
    /// Post:
    ///   - No CPU is on |thread|'s stack, and none touches |thread| again.
    static auto on_thread_dead(Thread *thread) -> void;

    /// Takes a caller that has stopped being runnable off its CPU: every block comes through here.
    ///
    /// Behavior: returns when the thread has been woken and picked again, perhaps on another CPU.
    /// A Dead thread is not woken.
    ///
    /// Pre:
    ///   - |curr| is the caller, and has written itself Parked, Suspended or Dead.
    ///   - Interrupts and preemption are off.
    ///   - |curr| holds no chain lock and is in no transaction.
    static auto park_thread(Thread *curr) -> void;

    /// Makes |thread| ready and returns the CPU it was queued on.
    ///
    /// Behavior: waits until no CPU is on |thread|'s stack. The caller keeps the PI lock. Another
    /// CPU may take the thread from the selected queue before it runs.
    TA_REQUIRES(thread->get_pi_lock())
    static auto unpark_thread(Thread *thread, UnparkOptions = UnparkOptions::None) -> CpuNum;

    /// Makes the threads of a wait queue's batch ready, and then asks each CPU that has to
    /// reschedule once.
    ///
    /// Behavior: takes and releases each thread's PI lock separately, and ends its wait under it. A
    /// woken thread that outranks the caller on this CPU runs before this returns, unless the
    /// caller holds preemption off or is in an interrupt handler: then it runs when that ends.
    ///
    /// Pre:
    ///   - A caller that holds a spin lock holds preemption off too.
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
    static auto upstream_thread_base_profile_changed(Thread const &upstream, Thread &target)
        -> void;

    /// Propagates |upstream|'s base profile change through an OwnedWaitQueue node whose previous
    /// inherited profile was |old_ipv|.
    static auto upstream_thread_base_profile_changed(Thread const &upstream, OwnedWaitQueue &target,
                                                     InheritedProfile const &old_ipv) -> void;

    /// Propagates |upstream|'s inherited profile across a newly added PI edge into |target|.
    template <typename Upstream>
    static auto join_node_to_pi_graph(Upstream const &upstream, Thread &target) -> void;

    /// Propagates |upstream|'s inherited profile across a newly added PI edge into an
    /// OwnedWaitQueue node whose previous inherited profile was |old_ipv|.
    template <typename Upstream>
    static auto join_node_to_pi_graph(Upstream const &upstream, OwnedWaitQueue &target,
                                      InheritedProfile const &old_ipv) -> void;

    /// Withdraws |upstream|'s inherited profile across a removed PI edge from |target|.
    template <typename Upstream>
    static auto split_node_from_pi_graph(Upstream &upstream, Thread &target) -> void;

    /// Withdraws |upstream|'s inherited profile across a removed PI edge from an OwnedWaitQueue
    /// node whose previous inherited profile was |old_ipv|.
    template <typename Upstream>
    static auto split_node_from_pi_graph(Upstream &upstream, OwnedWaitQueue &target,
                                         InheritedProfile const &old_ipv) -> void;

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
    /// disciplines under the run queue lock, then walks the waiting queues and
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
    explicit Scheduler(CpuNum cpunum);

    /// One for each CPU. Public for CPU_LOCAL_OBJECT, which defines it; the rest goes through
    /// current() and of().
    static mm::CpuLocal::Object<Scheduler> PER_CPU;

    /// Runs a cross-CPU balance pass in rank order under |mode|, pulling only from |victims|: every
    /// online CPU unless the caller narrows it.
    ///
    /// Returns:
    ///   - The number of waiting threads pulled onto this CPU.
    TA_EXCLUDES(get_lock())
    [[nodiscard]]
    auto balance(BalanceMode mode, CpuMask const &victims = Cpu::online_mask()) -> usize;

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
    friend class IdlePowerThread;
    friend struct SchedulerTestAccess;

    /// The adapters more than one of the scheduler's sources calls, in its private
    /// kernel/kernel/task/scheduler_impl.hpp.
    struct Impl;

    /// The adapters only scheduler.cpp calls, defined there.
    struct Local;

    static auto preempt(Thread *curr) -> void;
    static auto reschedule(Thread *curr) -> void;
    static auto yield_thread(Thread *curr) -> void;
    static auto yield_to_thread(Thread *curr, Thread *next) -> Status;

    static auto set_idling(bool on) -> void {
        auto &self = current();
        self.m_canary.verify<Self>();
        self.set_state(State::Idling, on);
    }

    /// How many times |cpu| has switched from one thread to another.
    [[nodiscard]]
    static auto num_switches(CpuNum cpu) -> u64;

    [[nodiscard]]
    static auto select_cpu_for(Thread &thread, UnparkOptions options) -> CpuNum;

    TA_REQUIRES(thread->get_pi_lock())
    static auto enforce_affinity(Thread *thread) -> void;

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

    /// Moves the queue's clock to now, and charges the running thread up to it.
    ///
    /// Behavior: comes right after the lock, in a scope that queues, dequeues or picks a thread or
    /// reads |m_clock|, so that the whole scope sees one instant. enqueue_thread() and
    /// dequeue_thread() assert it. A scope that only reads or sets up the queue leaves it out.
    TA_REQUIRES(get_lock())
    auto update_runtime() -> void;

    /// Asks this CPU to pick a thread anew: in place, or by an IPI from another CPU.
    TA_REQUIRES(get_lock())
    auto request_reschedule() -> void;

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto switch_context(Thread *curr, Thread *next) -> void;

    TA_NO_THREAD_SAFETY_ANALYSIS
    static auto complete_context_switch() -> void;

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

    auto drain_migrations() -> void;

    static auto finish_migration(Thread *thread, CpuMask &pending) -> void;

    auto set_state(State state, bool on) -> void;

    TA_REQUIRES(get_lock())
    auto put_prev_thread(Thread *thread, bool is_blocking) -> void;

    TA_REQUIRES(get_lock())
    auto set_next_thread(Thread *thread) -> void;

    static_assert(std::to_underlying(DisciplineKind::Normal) == 0 &&
                      std::to_underlying(DisciplineKind::Deadline) == 1,
                  "m_schedules order matches DisciplineKind enumerators");
    static constexpr auto NUM_DISCIPLINES = std::to_underlying(DisciplineKind::Count);

    gktl::Canary m_canary{this};

    /// Held with interrupts off by every holder because timer interrupt handlers also wake threads.
    lockdep::Lock<sync::SpinLock> m_rqlock{lockdep::lock_class<struct RunQueueLock>};

    CpuNum m_which_cpu;
    SchedTime m_clock TA_GUARDED(m_rqlock){};
    SchedTime m_curr_started_time TA_GUARDED(m_rqlock){};

    // Written under m_rqlock, and by init_first_thread() before the CPU schedules. No TA_GUARDED:
    // the owning CPU asserts against m_curr_thread with interrupts off prior to taking m_rqlock.
    Thread *m_curr_thread = nullptr;

    FairScheduler m_fair{};
    DeadlineScheduler m_deadline{};

    /// Per-discipline schedule table indexed by `DisciplineKind`.
    std::array<ISchedule *, NUM_DISCIPLINES> m_schedules{&m_fair, &m_deadline};

    std::atomic<usize> m_num_runnable{};
    static_assert(decltype(m_num_runnable)::is_always_lock_free);

    /// The log of the watch on this CPU, or null when nothing watches it.
    sched_checker::CountLog *m_count_log TA_GUARDED(m_rqlock) = nullptr;

    Thread *m_prev_thread;

    Thread *m_idle_thread;
    sched_domain::SchedDomain const *m_sched_domain = nullptr;
    sched_domain::SchedDomain const *m_llc_domain = nullptr;

    /// Accessed only by the owning CPU with interrupts off: running threads that left this CPU
    /// wait here until switch_context() switches off their stacks before drain_migrations()
    /// re-places them.
    Thread::MigratingList m_migrating_threads;

    static constexpr auto NUM_STATE = std::to_underlying(State::Count);
    static inline std::array<std::atomic<CpuMask>, NUM_STATE> STATES{};
};

[[nodiscard]]
FORCE_INLINE
inline auto Scheduler::current() -> Scheduler & {
    return Scheduler::PER_CPU.get();
}

[[nodiscard]]
FORCE_INLINE
inline auto Scheduler::of(CpuNum cpu) -> Scheduler & {
    return Scheduler::PER_CPU.get(cpu);
}

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULER_HPP
