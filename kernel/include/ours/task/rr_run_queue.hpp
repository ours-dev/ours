/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_RR_RUN_QUEUE_HPP
#define OURS_TASK_RR_RUN_QUEUE_HPP 1

#include <ours/compiler.hpp>
#include <ours/task/scheduler_state.hpp>

#include <gktl/canary.hpp>
#include <ustl/collections/intrusive/list.hpp>

namespace ours::task {
/// The round-robin discipline's per-CPU state: one FIFO of runnable contexts.
///
/// Held by RunQueue -- the per-CPU object a discipline is handed -- so that
/// RoundRobin reaches it straight off its own parameter instead of
/// recovering the whole Scheduler to find it. It is intrusive
/// through SchedulerState::m_rr_hook, a list hook distinct from the set hook Fair's
/// RunQueue uses: a SchedulerState is never on both queues, but the two containers
/// need different node shapes.
class RrRunQueue {
    using Self = RrRunQueue;

  public:
    FORCE_INLINE
    auto verify() const -> void {
        m_canary.verify<Self>();
    }

    /// Runnable contexts in arrival order; the head is the next to run. A
    /// context joins at the back and is stamped as the latest arrival.
    auto enqueue(SchedulerState &ctx) -> void;
    auto dequeue(SchedulerState &ctx) -> void;

    /// Puts back a context that dequeue() took out only to place it again
    /// (DequeueOptions::Save, then EnqueueOptions::Restore), where it stood:
    /// before the first context that arrived after it, by its stamp. Nothing
    /// about a thread that this discipline reads changes in between, so
    /// nothing should move it -- and putting it at the back would cost it its
    /// turn each time its profile changed, or each time a reschedule had to
    /// wait for its PI lock after picking it. A walk from the head as far as
    /// its place, which nothing caps: the head for a pick's thread, unless a
    /// directed yield named it, and anywhere for a change of profile.
    auto restore(SchedulerState &ctx) -> void;

    /// The context at the head of the FIFO, or null when it is empty.
    [[nodiscard]]
    auto peek() -> SchedulerState *;

    [[nodiscard]]
    FORCE_INLINE
    auto num_queued() const -> usize {
        return m_num_queued;
    }

    /// Calls |visit| on every queued context, from the head, until it
    /// answers false: this queue's part of RunQueue::for_each_thread(), which
    /// every discipline's queue type supplies. Under the run queue lock.
    template <typename Visit>
    auto for_each(Visit &&visit) -> void {
        for (auto &ctx: m_queue) {
            if (!visit(ctx)) {
                return;
            }
        }
    }

  private:
    using Queue = ustl::collections::intrusive::List<SchedulerState, SchedulerState::RrQueueOption>;

    gktl::Canary m_canary{this};
    Queue m_queue;
    usize m_num_queued = 0;
    /// Arrivals so far, the stamp of the next. Never wraps: a u64 of arrivals.
    u64 m_arrivals = 0;
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_RR_RUN_QUEUE_HPP
