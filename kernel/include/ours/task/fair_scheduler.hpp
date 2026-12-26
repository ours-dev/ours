/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_FAIR_SCHEDULER_HPP
#define OURS_TASK_FAIR_SCHEDULER_HPP 1

#include <ours/task/run_queue.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/schedule_op.hpp>

namespace ours::task {
/// The scheduler of Discipline::Normal on one CPU: Fair's run queue, and the calls of
/// `IScheduleOp` carried to `Fair`.
class FairScheduler final: public IScheduleOp {
    /// The tests' reading of the queue, under the CPU's run queue lock.
    friend struct SchedulerTestAccess;

  public:
    explicit FairScheduler(CpuSlot &cpu) : m_run_queue(cpu) {}

    auto enqueue_thread(Thread &thread, EnqueueOptions const options) -> Status override {
        return Fair::enqueue_thread(m_run_queue, &thread, options);
    }

    auto dequeue_thread(Thread &thread, DequeueOptions const options) -> Status override {
        return Fair::dequeue_thread(m_run_queue, &thread, options);
    }

    auto evaluate_next_thread(Thread &curr) -> ustl::Option<Thread &> override {
        auto *const next = Fair::evaluate_next_thread(m_run_queue, &curr);
        if (next == nullptr) {
            return ustl::none();
        }
        return ustl::some_ref(*next);
    }

    auto put_prev_thread(Thread &prev) -> void override {
        Fair::put_prev_thread(m_run_queue, &prev);
    }

    auto set_next_thread(Thread &next) -> void override {
        Fair::set_next_thread(m_run_queue, &next);
    }

    auto update_thread(Thread &curr, SchedDuration const elapsed) -> void override {
        Fair::update_thread(m_run_queue, &curr, elapsed);
    }

    auto slice_left(Thread &next) -> SchedDuration override {
        return Fair::slice_left(m_run_queue, &next);
    }

    auto evaluate_preempt(Thread &curr, Thread &thread, ustl::Option<Weight> const old_weight)
        -> bool override {
        return Fair::evaluate_preempt(m_run_queue, &curr, &thread, old_weight);
    }

    auto for_each_thread(ustl::function::Function<bool(Thread &)> const &visit) -> void override {
        m_run_queue.for_each_thread([&visit](Thread &thread) -> bool { return visit(thread); });
    }

    auto yield_thread(Thread &curr) -> void override {
        Fair::yield_thread(m_run_queue, &curr);
    }

    auto yield_to_thread(Thread &curr, Thread &next) -> Status override {
        return Fair::yield_to_thread(m_run_queue, &curr, &next);
    }

    auto on_thread_unpark(Thread &thread) -> void override {
        Fair::on_thread_unpark(m_run_queue, &thread);
    }

  private:
    RunQueue m_run_queue;
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_FAIR_SCHEDULER_HPP
