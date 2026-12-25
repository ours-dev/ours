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
#include <ours/time/timer_queue.hpp>

#include <atomic>

#include <gktl/canary.hpp>
#include <lockdep/lock_class.hpp>
#include <ustl/mem/container_of.hpp>

namespace ours::task {
/// One CPU's run queue: the lock, the CPU's identity, the scheduler clock, the discipline's queue,
/// and the bookkeeping a scheduling decision is made from. A discipline is handed it, and the
/// annotations of Schedule's methods name its lock.
///
/// Its fields are private and Scheduler is the one friend, so that a discipline can neither move
/// the clock past the one reading a run queue lock is held with (RunQueueGuard) nor change the
/// Scheduler's accounting. C++ friendship is class-wide: `friend class Fair` would hand Fair every
/// field.
class RunQueue {
    friend class Scheduler;

  public:
    /// Requests preemption on the CPU that owns this queue.
    ///
    /// Behavior: the queue may be another CPU's, whose running thread is charged by whoever takes
    /// its lock (RunQueueGuard). Nothing is sent to that CPU.
    auto mark_preempt_pending() -> void {
        // m_which_cpu, not add_pending()'s default, which is the CPU executing this call.
        m_curr_thread->preemption_state().add_pending(m_which_cpu);
    }

    /// The run queue lock, and the capability the annotations of Schedule's methods name.
    ///
    /// Behavior: public though the member is private, because clang checks access on the argument
    /// of a thread-safety attribute: `TA_REQUIRES(rq.m_rqlock)` in a discipline does not compile.
    /// Nothing stops a discipline from taking the lock itself.
    TA_RETURN_CAPABILITY(m_rqlock) FORCE_INLINE auto lock() -> lockdep::Lock<sync::SpinLock> & {
        return m_rqlock;
    }

    /// The CPU that owns this queue.
    ///
    /// Behavior: this can differ from `Cpu::id()` when a waker updates a remote queue.
    [[nodiscard]]
    FORCE_INLINE
    auto cpu() const -> CpuNum {
        return m_which_cpu;
    }

    /// The thread running on this queue's CPU.
    ///
    /// Behavior: not Thread::Current::get(), which names the calling CPU's
    /// thread. Read-only here: Scheduler writes it on the context switch.
    [[nodiscard]]
    FORCE_INLINE
    auto current() const -> Thread * {
        return m_curr_thread;
    }

    /// This CPU's queue of the discipline |Disci|.
    template <Discipline Disci>
    FORCE_INLINE
    auto queue() -> auto & {
        if constexpr (Disci == Discipline::Normal) {
            return m_normal_queue;
        } else {
            static_assert(Disci != Disci, "no run queue is registered for this discipline");
        }
    }

    FORCE_INLINE
    auto clock() const -> SchedTime {
        return m_clock;
    }

    /// Whether the running thread has been charged up to the last clock reading.
    [[nodiscard]]
    FORCE_INLINE
    auto is_current_charged() const -> bool {
        return m_curr_started_time == m_clock;
    }

    /// The time the running thread has run since it was last charged, which counts as charged from
    /// here on.
    ///
    /// Behavior: Scheduler::update_runtime() adds the answer to the running thread's execution time
    /// and passes it to a non-idle thread's discipline.
    ///
    /// Returns:
    ///   - Zero: the clock has not moved. The mark stays where it is.
    [[nodiscard]]
    FORCE_INLINE
    auto charge_current() -> SchedDuration {
        auto const now = clock();
        auto const elapsed = now - m_curr_started_time;
        if (elapsed <= SchedDuration{0}) [[unlikely]] {
            return SchedDuration{0};
        }

        m_curr_started_time = now;
        return elapsed;
    }

    /// Start the running thread's slice at now, charging nobody for what came
    /// before.
    ///
    /// Distinct from charge_current() on purpose. It is called when a *new*
    /// thread takes the CPU, where the interval since the mark belongs to the
    /// thread being replaced and has already been charged to it; folding the
    /// two together would charge that interval twice, once to each.
    FORCE_INLINE
    auto restart_current_slice() -> void {
        m_curr_started_time = clock();
    }

    /// Asks that |next| be the thread chosen at the next reschedule.
    ///
    /// Behavior: the nomination and the choice are two critical sections.
    /// Scheduler::yield_to_thread() records |next| and drops the lock;
    /// reschedule_common() reads it. prepare_next_thread() already returns
    /// the next thread, so this slot is the only write.
    FORCE_INLINE
    auto nominate(Thread *next) -> void {
        m_next_thread = next;
    }

    /// Sets this CPU's preemption deadline |delta| past the last clock reading.
    ///
    /// Behavior: forwards both the deadline and `m_clock` to the local `TimerQueue` so device
    /// programming reuses the run queue's clock sample.
    ///
    /// Pre:
    ///   - Called on the CPU that owns this queue with interrupts disabled.
    FORCE_INLINE
    auto set_preemption_deadline(SchedDuration const delta) -> void {
        DEBUG_ASSERT(m_which_cpu == mm::CpuLocal::current_cpu());
        time::TimerQueue::get().set_preemption_deadline(to_time_point(m_clock + delta),
                                                        to_time_point(m_clock));
    }

    /// Clears this CPU's preemption deadline while the idle thread runs.
    ///
    /// Pre:
    ///   - Called on the CPU that owns this queue with interrupts disabled.
    FORCE_INLINE
    auto clear_preemption_deadline() -> void {
        DEBUG_ASSERT(m_which_cpu == mm::CpuLocal::current_cpu());
        time::TimerQueue::get().set_preemption_deadline(INFINITE_TIME, to_time_point(m_clock));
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
    auto num_runnable() const -> usize {
        return m_num_runnable.load(std::memory_order_relaxed);
    }

    [[nodiscard]]
    auto total_weight() const -> Weight {
        return m_total_weight.load(std::memory_order_relaxed);
    }

    TA_REQUIRES(m_rqlock)
    auto account_enqueue(Weight const weight) -> void {
        m_num_runnable.store(num_runnable() + 1, std::memory_order_relaxed);
        m_total_weight.store(total_weight() + weight, std::memory_order_relaxed);
    }

    TA_REQUIRES(m_rqlock)
    auto account_dequeue(Weight const weight) -> void {
        auto const count = num_runnable();
        DEBUG_ASSERT(count > 0, "Dequeueing from empty runqueue on CPU[{}]", m_which_cpu);
        m_num_runnable.store(count - 1, std::memory_order_relaxed);
        m_total_weight.store(total_weight() - weight, std::memory_order_relaxed);
    }

    /// Calls |visit| on every thread queued on this CPU, over every
    /// discipline's queue, until it answers false: the scheduler's view of
    /// what waits here, for a question no discipline orders by -- which
    /// threads may run on another CPU, as this one goes offline
    /// (Scheduler::deactivate()). The running thread is not queued
    /// and is not visited. Each discipline's queue type supplies its part of
    /// the walk (for_each()).
    ///
    /// Private, for the scheduler, the one friend: a discipline is handed
    /// this RunQueue to see its own queue, not to walk the others'. Under the
    /// lock, and |visit| must not change the queues: a thread it picks is
    /// moved once the walk is over.
    template <typename Visit>
    auto for_each_thread(Visit &&visit) -> void {
        m_normal_queue.for_each(
            [&visit](SchedulerState &ctx) -> bool { return visit(*Thread::of(&ctx)); });
    }

    CpuNum m_which_cpu;
    /// Held with interrupts off by every holder: a timer's handler takes it
    /// from interrupt context to wake a thread (Scheduler::unpark_thread()),
    /// and a holder in thread context that the interrupt landed on would
    /// leave it spinning on its own CPU's lock.
    lockdep::Lock<sync::SpinLock> m_rqlock{lockdep::lock_class<struct RunQueueLock>()};

    SchedTime m_clock{};

    // The lock serializes writers. Unlocked readers need independent hints, not a snapshot
    // or publication of the threads themselves.
    std::atomic<Weight> m_total_weight{};
    std::atomic<usize> m_num_runnable{};
    static_assert(decltype(m_total_weight)::is_always_lock_free);
    static_assert(decltype(m_num_runnable)::is_always_lock_free);

    Thread *m_prev_thread;
    Thread *m_curr_thread;
    Thread *m_next_thread;
    SchedTime m_curr_started_time;
    SchedTime m_curr_preempt_time;

    /// Held with interrupts off, like m_rqlock. Guards the threads that left this CPU while they
    /// ran, kept here until the switch away from them is over and then queued on a CPU that takes
    /// them (Scheduler::process_migrating_threads()).
    lockdep::Lock<sync::SpinLock> m_migrating_threads_lock{
        lockdep::lock_class<struct MigratingThreadsLock>()};
    Thread::MigratingList m_migrating_threads;

    FairRunQueue m_normal_queue;

    SchedTime m_last_updated_time;
    SchedDuration m_total_expected_runtime;
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_RUN_QUEUE_HPP