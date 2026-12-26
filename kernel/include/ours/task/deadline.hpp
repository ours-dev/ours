/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_DEADLINE_HPP
#define OURS_TASK_DEADLINE_HPP 1

#include <ours/assert.hpp>
#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/scheduler_types.hpp>

#include <array>
#include <atomic>

#include <gktl/canary.hpp>
#include <ustl/collections/intrusive/set.hpp>
#include <ustl/function/function.hpp>
#include <ustl/option.hpp>

namespace ours::task {

/// Earliest-Deadline-First (EDF) waiting tree and active running slot for `Discipline::Deadline`.
///
/// Held directly inside each CPU's `DeadlineScheduler` under outer `Scheduler`'s run queue lock.
class DeadlineRunQueue {
    using Self = DeadlineRunQueue;

  public:
    FORCE_INLINE
    auto verify() const -> void {
        m_canary.verify<Self>();
    }

    /// Inserts |object| into the finish-time-ordered waiting tree.
    auto enqueue_object(SchedulerState &object) -> void;

    /// Removes |object| from the waiting tree.
    auto dequeue_object(SchedulerState &object) -> void;

    /// Records |object| as the deadline entity executing on this CPU.
    ///
    /// Behavior: |object| stays off the waiting tree while executing.
    FORCE_INLINE
    auto set_current(SchedulerState &object) -> void {
        m_current = &object;
    }

    /// Clears the executing deadline entity slot.
    FORCE_INLINE
    auto clear_current() -> void {
        m_current = nullptr;
    }

    /// The deadline entity executing on this CPU, or null when none runs here.
    [[nodiscard]]
    FORCE_INLINE
    auto current() const -> SchedulerState * {
        return m_current;
    }

    /// Whether no deadline thread waits in the tree.
    [[nodiscard]]
    FORCE_INLINE
    auto empty() const -> bool {
        return m_queue.empty();
    }

    FORCE_INLINE
    auto begin() {
        return m_queue.begin();
    }

    FORCE_INLINE
    auto end() {
        return m_queue.end();
    }

    /// Visits every queued deadline entity in earliest-deadline order until |visit| returns false.
    template <typename Visit>
    auto for_each(Visit &&visit) -> void {
        for (auto &object: m_queue) {
            if (!visit(object)) {
                return;
            }
        }
    }

    /// The number of waiting deadline entities in the tree, excluding `current()`.
    [[nodiscard]]
    FORCE_INLINE
    auto num_queued() const -> usize {
        return m_num_queued;
    }

  private:
    using Lesser = decltype([](SchedulerState const &x, SchedulerState const &y) noexcept {
        auto const &dx = x.deadline_state();
        auto const &dy = y.deadline_state();
        if (dx.finish_time != dy.finish_time) {
            return dx.finish_time < dy.finish_time;
        }
        return dx.start_time < dy.start_time;
    });
    using Queue = ustl::collections::intrusive::MultiSet<
        SchedulerState, ustl::collections::intrusive::ValueTraits<SchedulerState::RunQueueTraits<>>,
        ustl::collections::intrusive::Compare<Lesser>>;

    gktl::Canary m_canary{this};
    Queue m_queue;
    SchedulerState *m_current = nullptr;
    usize m_num_queued = 0;
};

/// Per-CPU non-throttling CBS/EDF scheduler for `Discipline::Deadline`, owning its
/// `DeadlineRunQueue`, atomic utilization hints, and placement policy under outer `Scheduler`.
class DeadlineScheduler final: public ISchedule {
    friend struct SchedulerTestAccess;

  public:
    /// Binds this per-CPU schedule instance to |cpu| and publishes it in the peer-hint table.
    auto init(CpuNum const cpu) -> void {
        DEBUG_ASSERT(cpu < MAX_CPU);
        m_cpu = cpu;
        INSTANCES[cpu] = this;
    }

    /// The number of active `Discipline::Deadline` threads on this CPU, running thread included.
    ///
    /// Behavior: exact under this CPU's run queue lock, and a relaxed hint when read unlocked.
    [[nodiscard]]
    FORCE_INLINE
    auto num_runnable() const -> usize {
        return m_num_runnable.load(std::memory_order_relaxed);
    }

    /// The combined effective utilization of active `Discipline::Deadline` threads on this CPU.
    ///
    /// Behavior: exact under this CPU's run queue lock, and a relaxed hint when read unlocked.
    [[nodiscard]]
    FORCE_INLINE
    auto utilization() const -> Utilization {
        return m_utilization.load(std::memory_order_relaxed);
    }

    auto enqueue_thread(Thread &thread, EnqueueOptions options) -> void override;
    [[nodiscard]]
    auto dequeue_thread(Thread &thread, DequeueOptions options) -> bool override;

    auto yield_thread(Thread &curr) -> void override;

    [[nodiscard]]
    auto pick_thread(Thread &curr) -> Thread * override;
    auto put_prev_thread(Thread &prev) -> void override;
    auto set_next_thread(Thread &next) -> void override;

    [[nodiscard]]
    auto update_thread(Thread &curr, SchedDuration elapsed) -> bool override;
    [[nodiscard]]
    auto next_event(SchedTime at) -> ustl::Option<SchedTime> override;
    [[nodiscard]]
    auto unpark_preempt(Thread &curr, Thread &thread) -> bool override;

    [[nodiscard]]
    auto profile_changed(Thread &curr, Thread &target, EffectiveProfile const &old_ep)
        -> bool override;
    auto switched_from(Thread &target) -> void override;
    [[nodiscard]]
    auto switched_to(Thread &curr, Thread &target) -> bool override;

    [[nodiscard]]
    auto on_thread_unpark(Thread &curr, Thread &thread, bool preempted, CpuMask const &pending)
        -> CpuMask override;
    [[nodiscard]]
    auto on_thread_affinity_changed(Thread &thread) -> CpuMask override;

    [[nodiscard]]
    auto select_thread_cpu(Thread &thread, CpuNum prev_cpu, UnparkOptions options)
        -> CpuNum override;
    [[nodiscard]]
    auto balance(BalanceMode mode, Puller &puller) -> usize override;
    auto for_each_waiting(ustl::function::Function<bool(Thread &)> const &visit) -> void override;

  private:
    [[nodiscard]]
    FORCE_INLINE
    static auto of(CpuNum const cpu) -> DeadlineScheduler const & {
        DEBUG_ASSERT(cpu < MAX_CPU && INSTANCES[cpu] != nullptr);
        return *INSTANCES[cpu];
    }

    [[nodiscard]]
    static auto pick_near(CpuNum from, Utilization needed, CpuMask const &candidates) -> CpuNum;

    [[nodiscard]]
    auto find_idle_peer(Thread const &waiter, CpuMask const &except) const -> CpuMask;

    [[nodiscard]]
    FORCE_INLINE
    auto evaluate_next_thread(Thread &curr) -> Thread *;

    DeadlineRunQueue m_queue;
    std::atomic<Utilization> m_utilization{};
    std::atomic<usize> m_num_runnable{};
    static_assert(decltype(m_utilization)::is_always_lock_free);
    static_assert(decltype(m_num_runnable)::is_always_lock_free);
    TimePoint<> m_next_balance{};
    CpuNum m_cpu = 0;

    static inline std::array<DeadlineScheduler *, MAX_CPU> INSTANCES{};
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_DEADLINE_HPP
