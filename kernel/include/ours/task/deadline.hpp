/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_DEADLINE_HPP
#define OURS_TASK_DEADLINE_HPP 1

#include <ours/assert.hpp>
#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_state.hpp>

#include <atomic>

#include <gktl/canary.hpp>
#include <ustl/collections/intrusive/set.hpp>

namespace ours::task::sched {

/// Per-CPU non-throttling CBS/EDF run queue for `DisciplineKind::Deadline`, owning its
/// finish-time-ordered waiting tree, running slot, and relaxed utilization hints.
///
/// Embedded directly in per-CPU `Scheduler`; queue mutations execute under outer `Scheduler`'s
/// run queue lock through global `DeadlineDiscipline`.
class DeadlineRunQueue {
    using Self = DeadlineRunQueue;
    friend class DeadlineDiscipline;
    friend struct task::SchedulerTestAccess;

  public:
    /// The number of active Deadline threads on this CPU, running thread included.
    ///
    /// Behavior: exact under this CPU's run queue lock, and a relaxed hint when read unlocked.
    [[nodiscard]]
    FORCE_INLINE
    auto num_runnable() const -> usize {
        return m_num_runnable.load(std::memory_order_relaxed);
    }

    /// The combined effective utilization of active Deadline threads counted by `num_runnable()`.
    ///
    /// Behavior: exact under this CPU's run queue lock, and an independent relaxed hint without it.
    [[nodiscard]]
    FORCE_INLINE
    auto utilization() const -> Utilization {
        return m_utilization.load(std::memory_order_relaxed);
    }

  private:
    using Lesser = decltype([](SchedulerState const &x, SchedulerState const &y) noexcept {
        if (x.m_deadline.finish_time != y.m_deadline.finish_time) {
            return x.m_deadline.finish_time < y.m_deadline.finish_time;
        }
        return x.m_deadline.start_time < y.m_deadline.start_time;
    });
    using Queue = ustl::collections::intrusive::MultiSet<
        SchedulerState, ustl::collections::intrusive::ValueTraits<SchedulerState::RunQueueTraits<>>,
        ustl::collections::intrusive::Compare<Lesser>>;

    gktl::Canary m_canary{this};
    Queue m_queue;
    SchedulerState *m_current = nullptr;
    usize m_num_queued = 0;
    std::atomic<Utilization> m_utilization{};
    std::atomic<usize> m_num_runnable{};
    static_assert(decltype(m_utilization)::is_always_lock_free);
    static_assert(decltype(m_num_runnable)::is_always_lock_free);
    TimePoint<> m_next_balance{};
};

} // namespace ours::task::sched

#endif // #ifndef OURS_TASK_DEADLINE_HPP
