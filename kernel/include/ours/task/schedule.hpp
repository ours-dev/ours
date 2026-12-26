/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULE_HPP
#define OURS_TASK_SCHEDULE_HPP 1

#include <ours/assert.hpp>
#include <ours/compiler.hpp>
#include <ours/status.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/run_queue.hpp>
#include <ours/task/scheduler_config.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_types.hpp>

#include <ustl/option.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::task {
/// [[=bits::Enumask]]
enum class EnqueueOptions {
    None,

    /// Paired with DequeueOptions::Sleep. Make thread runnable.
    WakeUp = 1_bit,

    /// The thread comes from another run queue. Scheduler::attach_thread() adds it for one that
    /// is Migrating.
    Migrated = 2_bit,

    /// Paired with DequeueOptions::Save
    Restore = 3_bit,

    /// Paired with DequeueOptions::Simulate. An enqueue that inserts nothing. Read by no
    /// discipline.
    Simulate = 4_bit,

    /// The thread goes to the front of the queue. Read by no discipline.
    Front = 10_bit,

    Initial = 11_bit,

    /// The thread stays on this CPU. Read by no discipline: a wakeup is kept on the calling CPU
    /// with UnparkOptions::ThisCpu.
    ThisCpu = 12_bit,
};
USTL_ENABLE_ENUM_BITMASK(EnqueueOptions);

/// [[=bits::Enumask]]
enum class DequeueOptions {
    None,

    /// Paired with EnqueueOptions::WakeUp. Make thread no longer runnable.
    Sleep = 1_bit,

    /// The thread leaves for another run queue. Passed by no caller: Scheduler::detach_thread()
    /// is called with None.
    Migrating = 2_bit,

    /// Paired with EnqueueOptions::Restore
    Save = 3_bit,

    /// Paired with EnqueueOptions::Simulate. A dequeue that takes nothing out. Read by no
    /// discipline.
    Simulate = 4_bit,

    /// The thread leaves the queue without delay: the discipline may not answer Status::Delayed.
    Delayed = 10_bit,
};
USTL_ENABLE_ENUM_BITMASK(DequeueOptions);

FORCE_INLINE
inline auto Fair::put_prev_thread(RunQueue &runtime, Thread *prev) -> void {
    auto &rq = runtime.queue<Discipline::Normal>();
    rq.verify();
    DEBUG_ASSERT(runtime.is_current_charged());

    rq.clear_current();
    auto &ctx = prev->scheduler_state();
    if (ctx.runqueue_state().is_active()) {
        rq.enqueue_object(ctx);
    }
}

FORCE_INLINE
inline auto Fair::set_next_thread(RunQueue &runtime, Thread *next) -> void {
    auto &rq = runtime.queue<Discipline::Normal>();
    rq.verify();

    auto &ctx = next->scheduler_state();
    if (ctx.runqueue_state().is_active()) {
        rq.dequeue_object(ctx);
    }
    rq.set_current(ctx);
    ctx.m_fair.is_awaiting_first_run = false;
    ctx.m_fair.has_yielded = false;
}

FORCE_INLINE
inline auto Fair::on_thread_unpark(RunQueue &runtime, Thread *thread) -> void {
    runtime.queue<Discipline::Normal>().verify();

    auto &ctx = thread->scheduler_state();
    ctx.m_wake_cpu = runtime.cpu();
    ctx.m_fair.is_awaiting_first_run = true;
}

FORCE_INLINE
inline auto Fair::yield_to_thread(RunQueue &runtime, Thread *curr, Thread *next) -> Status {
    runtime.queue<Discipline::Normal>().verify();
    DEBUG_ASSERT(curr == runtime.current());
    DEBUG_ASSERT(runtime.is_current_charged());

    runtime.nominate(next);
    return Status::Ok;
}

FORCE_INLINE
inline auto Fair::evaluate_preempt(RunQueue &runtime, Thread *curr, Thread *thread,
                                   ustl::Option<Weight> const old_weight) -> bool {
    if (!old_weight) {
        return true;
    }
    auto const weight = thread->scheduler_state().weight();
    if (thread == curr) {
        return weight < *old_weight && evaluate_next_thread(runtime, curr) != curr;
    }
    return weight > *old_weight && evaluate_next_thread(runtime, curr) == thread;
}

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULE_HPP
