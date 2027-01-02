/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_DEADLINE_HPP
#define OURS_TASK_DEADLINE_HPP 1

#include <ours/assert.hpp>
#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_state.hpp>

#include <array>
#include <atomic>

#include <gktl/canary.hpp>
#include <ustl/collections/intrusive/set.hpp>
#include <ustl/function/function.hpp>
#include <ustl/option.hpp>

namespace ours::task::sched {

/// Per-CPU non-throttling CBS/EDF scheduler for `DisciplineKind::Deadline`, owning its
/// finish-time-ordered waiting tree, running slot, atomic utilization hints, and placement policy
/// under outer `Scheduler`.
class DeadlineScheduler final: public ISchedule {
    using Self = DeadlineScheduler;
    friend struct task::SchedulerTestAccess;

  public:
    /// Binds this per-CPU schedule instance to |cpu| and publishes it in the peer-hint table.
    auto init(CpuNum const cpu) -> void {
        DEBUG_ASSERT(cpu < MAX_CPU);
        m_cpu = cpu;
        INSTANCES[cpu] = this;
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
    CpuNum m_cpu = 0;

    static inline std::array<DeadlineScheduler *, MAX_CPU> INSTANCES{};
};

} // namespace ours::task::sched

#endif // #ifndef OURS_TASK_DEADLINE_HPP
