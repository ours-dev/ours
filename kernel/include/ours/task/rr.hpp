/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_RR_HPP
#define OURS_TASK_RR_HPP 1

#include <ours/task/rr_run_queue.hpp>
#include <ours/task/run_queue.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler_state.hpp>

#include <gktl/canary.hpp>

namespace ours::task {
/// A deliberately plain round-robin discipline for bring-up: run the head of the FIFO for a fixed
/// slice, which ends at the CPU's preemption deadline, then move it to the back. No weighting, lag
/// or deadline. The Fair (EEVDF) discipline is the intended one; `sched_normal_discipline = "fair"`
/// selects it for Discipline::Normal in its place. Only the parts of Schedule the generic Scheduler
/// drives are implemented, and it keeps the RunQueue bookkeeping (curr_started_time) itself.
class RoundRobin final {
    using Self = RoundRobin;

  public:
    TA_REQUIRES(rq.lock())
    auto enqueue_thread(RunQueue &rq, Thread *, EnqueueOptions) -> Status;
    TA_REQUIRES(rq.lock())
    auto dequeue_thread(RunQueue &rq, Thread *, DequeueOptions) -> Status;

    TA_REQUIRES(rq.lock())
    auto yield_thread(RunQueue &rq, Thread *) -> void;
    TA_REQUIRES(rq.lock())
    auto yield_to_thread(RunQueue &rq, Thread *, Thread *) -> Status;

    TA_REQUIRES(rq.lock())
    auto evaluate_next_thread(RunQueue &rq, Thread *) -> Thread *;
    TA_REQUIRES(rq.lock())
    auto put_prev_thread(RunQueue &rq, Thread *) -> void;
    TA_REQUIRES(rq.lock())
    auto set_next_thread(RunQueue &rq, Thread *) -> void;
    [[nodiscard]]
    TA_REQUIRES(rq.lock()) auto slice_left(RunQueue &rq, Thread *) const -> SchedDuration;

    /// True for a thread that came, and false for one reweighted: no weight is read here, so that
    /// moves no thread ahead of the running one, and a reschedule would only cut its slice short.
    [[nodiscard]]
    auto evaluate_preempt(RunQueue &, Thread *curr, Thread *thread,
                          ustl::Option<Weight> old_weight) const -> bool;

    /// Charges |curr| and, when its slice is spent, starts the next one.
    TA_REQUIRES(rq.lock())
    auto update_thread(RunQueue &rq, Thread *curr) -> void;

    auto on_thread_init(RunQueue &, Thread *) -> void;
    auto on_thread_tick(RunQueue &, Thread *, bool queued) -> void;

    [[nodiscard]]
    TA_REQUIRES(rq.lock()) auto num_queued(RunQueue &rq) const -> usize;

  private:
    /// Charge |curr| for the time since it was last charged.
    static auto charge(RunQueue &, Thread *curr) -> void;
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_RR_HPP
