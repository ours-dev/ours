/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_FAIR_HPP
#define OURS_TASK_FAIR_HPP 1

#include <ours/compiler.hpp>
#include <ours/status.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/scheduler_types.hpp>

#include <gktl/canary.hpp>
#include <ustl/collections/intrusive/set.hpp>
#include <ustl/option.hpp>

namespace ours::task {
/// Fair (EEVDF) discipline's per-CPU run queue -- all of the Fair
/// discipline's per-CPU state. Held directly by the per-CPU RunQueue (see
/// RunQueue::queue<Discipline::Normal>()) rather than through its own CpuLocal
/// instance: the RunQueue is already per CPU, so a second, independent
/// per-CPU mechanism just for this queue would be redundant.
///
/// `Discipline` is fixed at compile time, so `RunQueue` holds each discipline's
/// queue directly instead of a type-erased slot. `Schedule` already separates
/// Fair's algorithm from `Scheduler`; this is only where the per-CPU data lives.
class FairRunQueue {
    using Self = FairRunQueue;

  public:
    FORCE_INLINE
    auto verify() const -> void {
        m_canary.verify<Self>();
    }

    auto enqueue_object(SchedulerState &object) -> void;

    auto dequeue_object(SchedulerState &object) -> void;

    /// |object| is the thread now running on this CPU. It is off the tree, and
    /// part of the average for as long as it is active (`sums()`).
    FORCE_INLINE
    auto set_current(SchedulerState &object) -> void {
        current_ = &object;
    }

    /// The running thread is going back to the tree, or has stopped wanting
    /// to run.
    FORCE_INLINE
    auto clear_current() -> void {
        current_ = nullptr;
    }

    /// The weighted mean of the virtual times of everything that wants to run
    /// here, the running thread included. It is the point of the queue at which
    /// a thread owes nothing and is owed nothing, and a thread is placed on it
    /// less the lag it carried.
    ///
    /// Moves the queue's zero to the mean on the way (`recenter()`), which is
    /// why it is not const. An empty queue has no mean and answers its zero.
    auto avg_vruntime() -> SchedDuration;

    /// Moves the zero to the weighted mean. The sums are valid for any zero, but
    /// an offset converts into `WeightedTime` only up to about 39 hours, so the
    /// zero has to follow the threads: it is moved at every placement and lag
    /// (`avg_vruntime()`) and whenever a request is replenished
    /// (`Fair::update_thread()`), which is what keeps a thread that is only ever
    /// re-picked from running away from it.
    auto recenter() -> void;

    /// Returns the lag of |object| relative to this runqueue.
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

    /// The weights of what is in the mean: the tree and the running thread.
    FORCE_INLINE
    auto total_weight() const -> Weight {
        return sums().weight;
    }

    /// The weighted sum of what is in the mean: the tree and the running thread.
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

    /// Calls |visit| on every queued entity, from the earliest virtual deadline,
    /// until it answers false: this queue's part of RunQueue::for_each_thread(),
    /// which every discipline's queue type supplies. Under the run queue lock.
    ///
    /// The running thread is off the tree and is not visited, though it is in
    /// the mean while it is active (`current_`, `sums()`). Under
    /// SCHED_DELAY_DEQUEUE the tree also holds the sleepers whose dequeue was
    /// delayed, and the walk visits them.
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

    /// Tracks how many threads the scheduler considers logically queued.
    /// Deliberately separate from enqueue_object/dequeue_object -- those
    /// also run for a thread that's merely being repositioned around a
    /// run (see Fair::put_prev_thread/set_next_object), which must not
    /// move this count.
    FORCE_INLINE
    auto inc_queued() -> void {
        m_num_queued += 1;
    }

    FORCE_INLINE
    auto dec_queued() -> void {
        m_num_queued -= 1;
    }

  private:
    /// |object|'s term in the weighted sum, see weighted_offset().
    [[nodiscard]]
    FORCE_INLINE
    auto term_of(SchedulerState const &object) const -> WeightedTime {
        return weighted_offset(object.vruntime() - zero_vruntime_, object.weight());
    }

    /// Moves the zero by |delta|, and the sum of the tree with it.
    auto update_zero_vruntime(SchedDuration const delta) -> void;

    /// Earliest virtual deadline first; the pick takes the first eligible one
    /// (Fair::evaluate_next_thread()).
    using Lesser = decltype([](SchedulerState const &x, SchedulerState const &y) noexcept {
        return x.virtual_deadline() < y.virtual_deadline();
    });
    using Queue = ustl::collections::intrusive::MultiSet<
        SchedulerState, ustl::collections::intrusive::ValueTraits<SchedulerState::RunQueueTraits<>>,
        ustl::collections::intrusive::Compare<Lesser>>;

    gktl::Canary m_canary{this};
    Queue queue_;
    /// The thread running on this CPU if it is one of Fair's. Not in `queue_`.
    SchedulerState *current_ = nullptr;
    /// The weights of what is in `queue_`.
    Weight weight_sum_;
    /// `weight * (vruntime - zero_vruntime_)` summed over what is in `queue_`.
    WeightedTime total_vruntime_;
    /// The point the offsets are taken from. A thread's term is its distance
    /// from it, so any value would do for the sums; keeping it at the mean
    /// keeps them small.
    SchedDuration zero_vruntime_;
    usize m_num_queued = 0;
};

/// Stateless EEVDF scheduling algorithm for Discipline::Normal.
///
/// Per-CPU state lives in FairRunQueue on the owning RunQueue, and per-thread state lives in
/// SchedulerState::m_fair.
class Fair final {
  public:
    /// Places |thread| into |runtime|'s Fair queue with |options|.
    ///
    /// Returns:
    ///   - Status::Ok: |thread| joined the discipline as active.
    static auto enqueue_thread(RunQueue &runtime, Thread *thread, EnqueueOptions options) -> Status;

    /// Removes |thread| from |runtime|'s Fair queue according to |options|.
    ///
    /// Returns:
    ///   - Status::Ok: |thread| left the discipline.
    ///   - Status::Delayed: an ineligible sleeper stayed queued under delayed dequeue.
    static auto dequeue_thread(RunQueue &runtime, Thread *thread, DequeueOptions options) -> Status;

    /// Selects the earliest-deadline eligible thread on |runtime|, considering |curr|.
    ///
    /// Returns:
    ///   - Non-null: the thread chosen to run next, which may be |curr|.
    ///   - Null: no active Normal thread is runnable on |runtime|.
    [[nodiscard]]
    static auto evaluate_next_thread(RunQueue &runtime, Thread *curr) -> Thread *;

    /// Computes the remaining real execution time before |next| must yield or be re-evaluated on
    /// |runtime|.
    [[nodiscard]]
    static auto slice_left(RunQueue &runtime, Thread *next) -> SchedDuration;

    /// Charges |elapsed| of real execution time to |curr| on |runtime| and renews spent requests.
    static auto update_thread(RunQueue &runtime, Thread *curr, SchedDuration elapsed) -> void;

    /// Forfeits the remainder of |curr|'s request on |runtime| and defers |curr| behind eligible
    /// waiters.
    static auto yield_thread(RunQueue &runtime, Thread *curr) -> void;

    /// Nominates |next| to run at the upcoming pick on |runtime| on behalf of |curr|.
    ///
    /// Returns:
    ///   - Status::Ok: |next| was recorded as nominated.
    [[nodiscard]]
    static auto yield_to_thread(RunQueue &runtime, Thread *curr, Thread *next) -> Status;

    /// Reports whether |thread|'s arrival or reweight from |old_weight| preempts |curr| on
    /// |runtime|.
    [[nodiscard]]
    static auto evaluate_preempt(RunQueue &runtime, Thread *curr, Thread *thread,
                                 ustl::Option<Weight> old_weight) -> bool;

    /// Returns |prev| from the CPU slot back to |runtime|'s waiting tree if still active.
    static auto put_prev_thread(RunQueue &runtime, Thread *prev) -> void;

    /// Installs |next| as |runtime|'s active running thread, removing it from the waiting tree.
    static auto set_next_thread(RunQueue &runtime, Thread *next) -> void;

    /// Records wakeup placement metadata on |thread| after enqueue into |runtime|.
    static auto on_thread_unpark(RunQueue &runtime, Thread *thread) -> void;

  private:
    static auto try_to_delay_dequeue(RunQueue &runtime, SchedulerState &ctx, DequeueOptions options)
        -> bool;
    static auto adjust_vlag(RunQueue &runtime, SchedulerState &ctx, EnqueueOptions options) -> void;
    static auto update_vlag(RunQueue &runtime, SchedulerState &object) -> void;
    static auto start_request(SchedulerState &object) -> void;
    static auto resume_request(SchedulerState &object) -> void;
    static auto owed_limit(SchedulerState const &object) -> WeightedTime;
    static auto take_owed(SchedulerState &object, bool is_alone) -> WeightedTime;
    static auto collect_debt(RunQueue &runtime) -> void;
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_FAIR_HPP
