/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_FAIR_HPP
#define OURS_TASK_FAIR_HPP 1

#include <ours/assert.hpp>
#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_state.hpp>

#include <atomic>

#include <gktl/canary.hpp>
#include <ustl/collections/intrusive/set.hpp>

namespace ours::task::sched {
/// Fair (EEVDF) discipline's per-CPU run queue, running pointer, virtual-time sums, nomination
/// slot, and relaxed load hints.
///
/// Embedded directly in per-CPU `Scheduler`; queue mutations execute under outer `Scheduler`'s
/// run queue lock through global `FairDiscipline`.
class FairRunQueue {
    using Self = FairRunQueue;
    friend class FairDiscipline;
    friend struct task::SchedulerTestAccess;

  public:
    FORCE_INLINE
    auto verify() const -> void {
        m_canary.verify<Self>();
    }

    /// Inserts |object| into the deadline-ordered waiting tree and updates the tree sums.
    auto enqueue_object(SchedulerState &object) -> void;

    /// Removes |object| from the waiting tree and subtracts its contribution from the tree sums.
    auto dequeue_object(SchedulerState &object) -> void;

    /// Records |object| as the entity executing on this CPU.
    ///
    /// Behavior: |object| stays off the waiting tree and contributes to `sums()` while active.
    FORCE_INLINE
    auto set_current(SchedulerState &object) -> void {
        current_ = &object;
    }

    /// Clears the executing entity slot when it returns to the tree or stops competing.
    FORCE_INLINE
    auto clear_current() -> void {
        current_ = nullptr;
    }

    /// The entity executing on this CPU under Fair, or null when Fair owns no running thread here.
    [[nodiscard]]
    FORCE_INLINE
    auto current() const -> SchedulerState * {
        return current_;
    }

    /// The weighted mean virtual time of all active entities on this CPU, running thread included.
    ///
    /// Behavior: recenters `zero_vruntime()` to the mean on the way, and returns `zero_vruntime()`
    /// unchanged when no active weight is present.
    auto avg_vruntime() -> SchedDuration;

    /// Shifts `zero_vruntime()` to the weighted mean so per-entity offsets remain bounded within
    /// `WeightedTime` range.
    auto recenter() -> void;

    /// The virtual-time lag of |object| relative to `avg_vruntime()`.
    FORCE_INLINE
    auto lag_of(SchedulerState &object) -> SchedDuration {
        return avg_vruntime() - object.vruntime();
    }

    /// The weighted sum and combined weight of what is in the mean: the tree and any active
    /// running thread.
    struct Sums {
        WeightedTime total;
        Weight weight;
    };

    /// Whether no thread waits in the tree.
    [[nodiscard]]
    FORCE_INLINE
    auto empty() const -> bool {
        return queue_.empty();
    }

    /// The weighted sum and combined weight of the tree and any active running thread.
    [[nodiscard]]
    FORCE_INLINE
    auto sums() const -> Sums {
        auto terms = Sums{total_vruntime_, weight_sum_};
        if (current_ != nullptr && current_->runqueue_state().is_active()) {
            terms.total += term_of(*current_);
            terms.weight += current_->weight();
        }
        return terms;
    }

    /// Whether |object| is owed service against a precomputed |terms| snapshot.
    [[nodiscard]]
    FORCE_INLINE
    auto is_eligible(SchedulerState const &object, Sums const &terms) const -> bool {
        return offset_is_eligible(terms.total, terms.weight, object.vruntime() - zero_vruntime_);
    }

    /// Whether |object| is owed service: its lag is not negative.
    ///
    /// Behavior: compares against `sums()`, the same pair `avg_vruntime()` uses, so the running
    /// thread is included in both.
    [[nodiscard]]
    FORCE_INLINE
    auto is_eligible(SchedulerState const &object) const -> bool {
        return is_eligible(object, sums());
    }

    /// The combined weight of the waiting tree and any active running thread.
    FORCE_INLINE
    auto total_weight() const -> Weight {
        return sums().weight;
    }

    /// The weighted virtual-time offset sum of the waiting tree and any active running thread.
    FORCE_INLINE
    auto total_vruntime() const -> WeightedTime {
        return sums().total;
    }

    FORCE_INLINE
    auto zero_vruntime() const -> SchedDuration {
        return zero_vruntime_;
    }

    FORCE_INLINE
    auto begin() {
        return queue_.begin();
    }

    FORCE_INLINE
    auto end() {
        return queue_.end();
    }

    /// Visits every queued entity in virtual-deadline order until |visit| returns false.
    ///
    /// Behavior: excludes `current()`. When `SCHED_DELAY_DEQUEUE` is enabled, delayed sleepers
    /// still residing in the tree are visited as well.
    template <typename Visit>
    auto for_each(Visit &&visit) -> void {
        for (auto &object: queue_) {
            if (!visit(object)) {
                return;
            }
        }
    }

    FORCE_INLINE
    auto num_queued() const -> usize {
        return m_num_queued;
    }

    /// Increments the count of logically queued waiting entities.
    ///
    /// Behavior: kept separate from `enqueue_object()` / `dequeue_object()` because context-switch
    /// repositioning around `current_` must not move the logical queue depth.
    FORCE_INLINE
    auto inc_queued() -> void {
        m_num_queued += 1;
    }

    /// Decrements the count of logically queued waiting entities.
    FORCE_INLINE
    auto dec_queued() -> void {
        m_num_queued -= 1;
    }

    /// The number of active Normal threads on this CPU, running thread included.
    ///
    /// Behavior: exact under this CPU's run queue lock, and a relaxed hint when read unlocked.
    [[nodiscard]]
    FORCE_INLINE
    auto num_runnable() const -> usize {
        return m_num_runnable.load(std::memory_order_relaxed);
    }

    /// The combined weight of active Normal threads counted by `num_runnable()`.
    ///
    /// Behavior: exact under this CPU's run queue lock, and an independent relaxed hint without it.
    [[nodiscard]]
    FORCE_INLINE
    auto load() const -> Weight {
        return m_load.load(std::memory_order_relaxed);
    }

  private:
    [[nodiscard]]
    FORCE_INLINE
    auto term_of(SchedulerState const &object) const -> WeightedTime {
        return weighted_offset(object.vruntime() - zero_vruntime_, object.weight());
    }

    auto update_zero_vruntime(SchedDuration delta) -> void;

    using Lesser = decltype([](SchedulerState const &x, SchedulerState const &y) noexcept {
        return x.virtual_deadline() < y.virtual_deadline();
    });
    using Queue = ustl::collections::intrusive::MultiSet<
        SchedulerState, ustl::collections::intrusive::ValueTraits<SchedulerState::RunQueueTraits<>>,
        ustl::collections::intrusive::Compare<Lesser>>;

    gktl::Canary m_canary{this};
    Queue queue_;
    /// The thread running on this CPU if it belongs to Fair. Not in `queue_`.
    SchedulerState *current_ = nullptr;
    /// The weights of what is in `queue_`.
    Weight weight_sum_;
    /// `weight * (vruntime - zero_vruntime_)` summed over what is in `queue_`.
    WeightedTime total_vruntime_;
    /// The origin offsets are measured against; kept near the mean to prevent overflow.
    SchedDuration zero_vruntime_;
    usize m_num_queued = 0;

    Thread *m_nominated = nullptr;
    std::atomic<Weight> m_load{};
    std::atomic<usize> m_num_runnable{};
    static_assert(decltype(m_load)::is_always_lock_free);
    static_assert(decltype(m_num_runnable)::is_always_lock_free);
    TimePoint<> m_next_balance{};
    bool m_had_cpu = false;
};

} // namespace ours::task::sched

#endif // #ifndef OURS_TASK_FAIR_HPP
