/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULE_HPP
#define OURS_TASK_SCHEDULE_HPP 1

#include <ours/assert.hpp>
#include <ours/compiler.hpp>
#include <ours/lockdep.hpp>
#include <ours/status.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/run_queue.hpp>
#include <ours/task/scheduler_config.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_types.hpp>

#include <array>
#include <utility>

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

/// Static closed-enum dispatch from Discipline to its scheduling implementation.
///
/// Discipline is a closed kernel enum (DISCIPLINES_BY_RANK). Fair implements Discipline::Normal;
/// adding an implementation for Discipline::Deadline updates the switches here in one place.
class Schedule final {
  public:
    static_assert(std::to_underlying(Discipline::Count) == 2,
                  "Schedule switches cover Normal and Deadline");

    /// Places |thread| into |runtime|'s queue for |discipline| with |options|.
    ///
    /// Returns:
    ///   - Status::Ok: |thread| joined the discipline as active.
    TA_REQUIRES(runtime.lock())
    FORCE_INLINE
    static auto enqueue_thread(Discipline const discipline, RunQueue &runtime, Thread *thread,
                               EnqueueOptions const options) -> Status {
        switch (discipline) {
            case Discipline::Normal:
                return Fair::enqueue_thread(runtime, thread, options);
            case Discipline::Deadline:
            case Discipline::Count:
                unimplemented(discipline);
        }
    }

    /// Removes |thread| from |runtime|'s queue for |discipline| with |options|.
    ///
    /// Returns:
    ///   - Status::Ok: |thread| left the discipline.
    ///   - Status::Delayed: an ineligible sleeper stayed queued under delayed dequeue.
    TA_REQUIRES(runtime.lock())
    FORCE_INLINE
    static auto dequeue_thread(Discipline const discipline, RunQueue &runtime, Thread *thread,
                               DequeueOptions const options) -> Status {
        switch (discipline) {
            case Discipline::Normal:
                return Fair::dequeue_thread(runtime, thread, options);
            case Discipline::Deadline:
            case Discipline::Count:
                unimplemented(discipline);
        }
    }

    /// Selects the highest-ranked runnable thread across implemented disciplines on |runtime|,
    /// considering |curr|.
    ///
    /// Returns:
    ///   - Non-null: the thread chosen to run next, which may be |curr|.
    ///   - Null: no discipline has a runnable thread on |runtime|.
    TA_REQUIRES(runtime.lock())
    [[nodiscard]]
    FORCE_INLINE
    static auto evaluate_next_thread(RunQueue &runtime, Thread *curr) -> Thread * {
        static_assert(DISCIPLINES_BY_RANK == std::array{Discipline::Deadline, Discipline::Normal});
        return Fair::evaluate_next_thread(runtime, curr);
    }

    /// Computes how long |next| may run under |discipline| on |runtime| before the next pick.
    TA_REQUIRES(runtime.lock())
    [[nodiscard]]
    FORCE_INLINE
    static auto slice_left(Discipline const discipline, RunQueue &runtime, Thread *next)
        -> SchedDuration {
        switch (discipline) {
            case Discipline::Normal:
                return Fair::slice_left(runtime, next);
            case Discipline::Deadline:
            case Discipline::Count:
                unimplemented(discipline);
        }
    }

    /// Charges |elapsed| of real execution time to |curr| under |discipline| on |runtime|.
    TA_REQUIRES(runtime.lock())
    FORCE_INLINE
    static auto update_thread(Discipline const discipline, RunQueue &runtime, Thread *curr,
                              SchedDuration const elapsed) -> void {
        switch (discipline) {
            case Discipline::Normal:
                Fair::update_thread(runtime, curr, elapsed);
                return;
            case Discipline::Deadline:
            case Discipline::Count:
                unimplemented(discipline);
        }
    }

    /// Yields the CPU on behalf of |curr| under |discipline| on |runtime|.
    TA_REQUIRES(runtime.lock())
    FORCE_INLINE
    static auto yield_thread(Discipline const discipline, RunQueue &runtime, Thread *curr) -> void {
        switch (discipline) {
            case Discipline::Normal:
                Fair::yield_thread(runtime, curr);
                return;
            case Discipline::Deadline:
            case Discipline::Count:
                unimplemented(discipline);
        }
    }

    /// Nominates |next| to run after |curr| under |discipline| on |runtime|.
    ///
    /// Returns:
    ///   - Status::Ok: |next| was nominated for the upcoming pick.
    TA_REQUIRES(runtime.lock())
    [[nodiscard]]
    FORCE_INLINE
    static auto yield_to_thread(Discipline const discipline, RunQueue &runtime, Thread *curr,
                                Thread *next) -> Status {
        switch (discipline) {
            case Discipline::Normal:
                return Fair::yield_to_thread(runtime, curr, next);
            case Discipline::Deadline:
            case Discipline::Count:
                unimplemented(discipline);
        }
    }

    /// Reports whether |thread|'s arrival or reweight from |old_weight| preempts |curr| under
    /// |discipline| on |runtime|.
    TA_REQUIRES(runtime.lock())
    [[nodiscard]]
    FORCE_INLINE
    static auto evaluate_preempt(Discipline const discipline, RunQueue &runtime, Thread *curr,
                                 Thread *thread, ustl::Option<Weight> const old_weight) -> bool {
        switch (discipline) {
            case Discipline::Normal:
                return Fair::evaluate_preempt(runtime, curr, thread, old_weight);
            case Discipline::Deadline:
            case Discipline::Count:
                unimplemented(discipline);
        }
    }

    /// Returns |prev| from the CPU slot to |runtime|'s queue under |discipline|.
    TA_REQUIRES(runtime.lock())
    FORCE_INLINE
    static auto put_prev_thread(Discipline const discipline, RunQueue &runtime, Thread *prev)
        -> void {
        switch (discipline) {
            case Discipline::Normal:
                Fair::put_prev_thread(runtime, prev);
                return;
            case Discipline::Deadline:
            case Discipline::Count:
                unimplemented(discipline);
        }
    }

    /// Installs |next| as the running thread of |runtime| under |discipline|.
    TA_REQUIRES(runtime.lock())
    FORCE_INLINE
    static auto set_next_thread(Discipline const discipline, RunQueue &runtime, Thread *next)
        -> void {
        switch (discipline) {
            case Discipline::Normal:
                Fair::set_next_thread(runtime, next);
                return;
            case Discipline::Deadline:
            case Discipline::Count:
                unimplemented(discipline);
        }
    }

    /// Records wakeup placement metadata on |thread| under |discipline| after enqueue on |runtime|.
    TA_REQUIRES(runtime.lock())
    FORCE_INLINE
    static auto on_thread_unpark(Discipline const discipline, RunQueue &runtime, Thread *thread)
        -> void {
        switch (discipline) {
            case Discipline::Normal:
                Fair::on_thread_unpark(runtime, thread);
                return;
            case Discipline::Deadline:
            case Discipline::Count:
                unimplemented(discipline);
        }
    }

  private:
    [[noreturn]]
    FORCE_INLINE
    static auto unimplemented(Discipline const discipline) -> void {
        DEBUG_ASSERT(false, "No schedule for discipline[{}]", std::to_underlying(discipline));
        __builtin_unreachable();
    }
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULE_HPP
