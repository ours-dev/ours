/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_RUN_QUEUE_HPP
#define OURS_TASK_RUN_QUEUE_HPP 1

#include <ours/mm/cpu_local.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/scheduler_types.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <lockdep/lock_class.hpp>
#include <ustl/mem/container_of.hpp>

namespace ours::task {
/// The per-CPU capability view handed to a scheduling discipline: the queue lock, the owning CPU,
/// the sampled queue clock, the running thread, the directed-yield nomination slot, and each
/// discipline's own queue.
///
/// Fields are private and `Scheduler` is the sole friend so a discipline cannot advance the clock
/// behind `RunQueueGuard`, double-charge the running thread, alter cross-discipline load counters,
/// or touch context-switch and migration state.
class RunQueue {
    friend class Scheduler;

  public:
    /// Requests preemption on the CPU that owns this queue.
    ///
    /// Behavior: the queue may belong to another CPU whose running thread is charged under its
    /// `RunQueueGuard`. Sends no IPI on its own.
    FORCE_INLINE
    auto mark_preempt_pending() -> void {
        // m_which_cpu, not add_pending()'s default, which is the CPU executing this call.
        m_curr_thread->preemption_state().add_pending(m_which_cpu);
    }

    /// Returns the run queue lock capability named by `Schedule`'s `TA_REQUIRES` annotations.
    TA_RETURN_CAPABILITY(m_rqlock) FORCE_INLINE auto lock() -> lockdep::Lock<sync::SpinLock> & {
        return m_rqlock;
    }

    /// Returns the CPU that owns this queue, which differs from the executing CPU on remote wakes.
    [[nodiscard]]
    FORCE_INLINE
    auto cpu() const -> CpuNum {
        return m_which_cpu;
    }

    /// Returns the thread currently running on this queue's CPU.
    [[nodiscard]]
    FORCE_INLINE
    auto current() const -> Thread * {
        return m_curr_thread;
    }

    /// Returns this CPU's queue for discipline |Disci|.
    template <Discipline Disci>
    FORCE_INLINE
    auto queue() -> auto & {
        if constexpr (Disci == Discipline::Normal) {
            return m_normal_queue;
        } else {
            static_assert(Disci != Disci, "no run queue is registered for this discipline");
        }
    }

    /// Returns the monotonic queue clock sampled when `RunQueueGuard` acquired `lock()`.
    [[nodiscard]]
    FORCE_INLINE
    auto clock() const -> SchedTime {
        return m_clock;
    }

    /// Reports whether the running thread has been charged up to `clock()`.
    [[nodiscard]]
    FORCE_INLINE
    auto is_current_charged() const -> bool {
        return m_curr_started_time == m_clock;
    }

    /// Nominates |next| to be chosen at the upcoming reschedule on this queue's CPU.
    FORCE_INLINE
    auto nominate(Thread *next) -> void {
        m_next_thread = next;
    }

  private:
    FORCE_INLINE
    auto update_clock() -> SchedTime {
        auto const reading = to_sched_time(time::SteadyClock::now());
        if (reading > m_clock) {
            m_clock = reading;
        }
        return m_clock;
    }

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

    /// Visits every waiting thread across all disciplines' queues on this CPU until |visit|
    /// returns false; excludes the running thread.
    template <typename Visit>
    auto for_each_thread(Visit &&visit) -> void {
        m_normal_queue.for_each(
            [&visit](SchedulerState &ctx) -> bool { return visit(*Thread::of(&ctx)); });
    }

    CpuNum m_which_cpu{};
    /// Held with interrupts off by every holder because timer interrupt handlers also wake threads.
    lockdep::Lock<sync::SpinLock> m_rqlock{lockdep::lock_class<struct RunQueueLock>()};

    SchedTime m_clock{};
    SchedTime m_curr_started_time{};

    Thread *m_curr_thread = nullptr;
    Thread *m_next_thread = nullptr;

    FairRunQueue m_normal_queue;
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_RUN_QUEUE_HPP
