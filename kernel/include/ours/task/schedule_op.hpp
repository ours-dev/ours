/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULE_OP_HPP
#define OURS_TASK_SCHEDULE_OP_HPP 1

#include <ours/status.hpp>
#include <ours/task/scheduler_types.hpp>

#include <ustl/function/function.hpp>
#include <ustl/option.hpp>

namespace ours::task {
class Thread;

/// What `Scheduler` asks of the scheduler of one discipline on one CPU.
///
/// An implementation owns the queue of its discipline. Every call is made under the CPU's run queue
/// lock, which the implementation neither takes nor sees.
class IScheduleOp {
  public:
    /// Places |thread| in the queue.
    ///
    /// Returns:
    ///   - Status::Ok: |thread| joined the discipline as active.
    virtual auto enqueue_thread(Thread &thread, EnqueueOptions options) -> Status = 0;

    /// Removes |thread| from the queue.
    ///
    /// Returns:
    ///   - Status::Ok: |thread| left the discipline.
    ///   - Status::Delayed: a sleeper was left in the queue.
    virtual auto dequeue_thread(Thread &thread, DequeueOptions options) -> Status = 0;

    /// The thread of this discipline to run next, |curr| among the candidates.
    ///
    /// Returns:
    ///   - None: no thread of this discipline is runnable.
    [[nodiscard]]
    virtual auto evaluate_next_thread(Thread &curr) -> ustl::Option<Thread &> = 0;

    /// Puts back |prev|, which is leaving the CPU.
    virtual auto put_prev_thread(Thread &prev) -> void = 0;

    /// Takes up |next| as the running thread.
    virtual auto set_next_thread(Thread &next) -> void = 0;

    /// Charges |elapsed| of running to |curr|.
    virtual auto update_thread(Thread &curr, SchedDuration elapsed) -> void = 0;

    /// The time |next| may run before the CPU has to pick again.
    [[nodiscard]]
    virtual auto slice_left(Thread &next) -> SchedDuration = 0;

    /// Whether |thread|, which arrived or changed weight, makes the CPU pick again.
    ///
    /// Behavior: |curr| is the running thread, and |old_weight| is none for a thread that arrived.
    [[nodiscard]]
    virtual auto evaluate_preempt(Thread &curr, Thread &thread, ustl::Option<Weight> old_weight)
        -> bool = 0;

    /// Calls |visit| on every thread waiting in the queue until it answers false.
    ///
    /// Behavior: the running thread is not visited.
    virtual auto for_each_thread(ustl::function::Function<bool(Thread &)> const &visit) -> void = 0;

    /// Ends |curr|'s turn early.
    virtual auto yield_thread([[maybe_unused]] Thread &curr) -> void {}

    /// Nominates |next| to run in |curr|'s stead.
    ///
    /// Returns:
    ///   - Status::Ok: |next| was nominated for the upcoming pick.
    ///   - Status::NotSupported: the discipline has no directed yield.
    [[nodiscard]]
    virtual auto yield_to_thread([[maybe_unused]] Thread &curr, [[maybe_unused]] Thread &next)
        -> Status {
        return Status::NotSupported;
    }

    /// Tells the discipline that |thread| was woken into its queue.
    virtual auto on_thread_unpark([[maybe_unused]] Thread &thread) -> void {}

  protected:
    // Not virtual: nothing destroys an implementation through this interface.
    ~IScheduleOp() = default;
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULE_OP_HPP
