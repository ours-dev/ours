/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_RUN_QUEUE_HPP
#define OURS_TASK_RUN_QUEUE_HPP 1

#include <ours/mm/cpu_local.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/scheduler_types.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <ustl/mem/container_of.hpp>

namespace ours::task {
/// The facts of one CPU's scheduling: which CPU it is, its run queue clock, the thread it runs and
/// the one a directed yield nominated.
///
/// `Scheduler` owns it. Fields are private and `Scheduler` is the sole friend so that nothing else
/// can advance the clock behind `RunQueueGuard` or double-charge the running thread.
class CpuSlot {
    friend class Scheduler;

  public:
    /// Requests preemption on this CPU.
    ///
    /// Behavior: this may be another CPU whose running thread is charged under its
    /// `RunQueueGuard`. Sends no IPI on its own.
    FORCE_INLINE
    auto mark_preempt_pending() -> void {
        // m_which_cpu, not add_pending()'s default, which is the CPU executing this call.
        m_curr_thread->preemption_state().add_pending(m_which_cpu);
    }

    /// The CPU described, which differs from the executing CPU on remote wakes.
    [[nodiscard]]
    FORCE_INLINE
    auto cpu() const -> CpuNum {
        return m_which_cpu;
    }

    /// The thread running on this CPU.
    [[nodiscard]]
    FORCE_INLINE
    auto current() const -> Thread * {
        return m_curr_thread;
    }

    /// The monotonic queue clock sampled when `RunQueueGuard` took the run queue lock.
    [[nodiscard]]
    FORCE_INLINE
    auto clock() const -> SchedTime {
        return m_clock;
    }

    /// Whether the running thread has been charged up to `clock()`.
    [[nodiscard]]
    FORCE_INLINE
    auto is_current_charged() const -> bool {
        return m_curr_started_time == m_clock;
    }

    /// Nominates |next| to be chosen at the upcoming reschedule on this CPU.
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

    CpuNum m_which_cpu{};

    SchedTime m_clock{};
    SchedTime m_curr_started_time{};

    Thread *m_curr_thread = nullptr;
    Thread *m_next_thread = nullptr;
};

/// What `Fair` is handed: its own queue, and the CPU's facts as far as it may read and ask.
class RunQueue {
    friend class FairScheduler;

  public:
    explicit RunQueue(CpuSlot &cpu) : m_cpu(cpu) {}

    /// Requests preemption on the CPU that owns this queue, as CpuSlot::mark_preempt_pending().
    FORCE_INLINE
    auto mark_preempt_pending() -> void {
        m_cpu.mark_preempt_pending();
    }

    /// The CPU that owns this queue.
    [[nodiscard]]
    FORCE_INLINE
    auto cpu() const -> CpuNum {
        return m_cpu.cpu();
    }

    /// The thread running on this queue's CPU.
    [[nodiscard]]
    FORCE_INLINE
    auto current() const -> Thread * {
        return m_cpu.current();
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

    /// Whether the running thread has been charged up to `clock()`.
    [[nodiscard]]
    FORCE_INLINE
    auto is_current_charged() const -> bool {
        return m_cpu.is_current_charged();
    }

    /// Nominates |next| to be chosen at the upcoming reschedule on this queue's CPU.
    FORCE_INLINE
    auto nominate(Thread *next) -> void {
        m_cpu.nominate(next);
    }

  private:
    /// Visits every thread waiting in this queue until |visit| returns false; excludes the running
    /// thread.
    template <typename Visit>
    auto for_each_thread(Visit &&visit) -> void {
        m_normal_queue.for_each(
            [&visit](SchedulerState &ctx) -> bool { return visit(*Thread::of(&ctx)); });
    }

    CpuSlot &m_cpu;
    FairRunQueue m_normal_queue;
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_RUN_QUEUE_HPP
