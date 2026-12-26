/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_BALANCER_HPP
#define OURS_TASK_BALANCER_HPP 1

#include <ours/cpu_mask.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/types.hpp>

#include <ustl/option.hpp>

namespace ours::task {
/// Cross-CPU placement and work-pulling helper prior to discipline-owned balancing.
class Scheduler::Balancer {
  public:
    using Current = mm::CpuLocal::Current<Balancer>;

    /// Pulls waiting threads from a busier CPU when StealPolicy::balance_period() has elapsed.
    ///
    /// Pre:
    ///   - Called on the local CPU (`Balancer::Current::get()`) from preemption with no run queue
    ///     lock held.
    auto balance_if_due() -> void;

    /// Selects a target CPU for |thread| near the CPU it last ran on.
    ///
    /// Pre:
    ///   - |thread|'s hard affinity includes at least one online CPU.
    static auto select_target_cpu(Thread *thread) -> CpuNum;

    /// Pulls queued threads onto |thief| from the busiest eligible CPU in |victims|.
    ///
    /// Returns:
    ///   - The number of threads queued onto |thief|, or 0 when nothing was taken.
    [[nodiscard]]
    static auto steal_work(CpuNum thief, CpuMask const &victims) -> usize;

    /// Finds an idle sibling or peer CPU to wake so it can pull a waiting thread from |busy|.
    [[nodiscard]]
    static auto idle_cpu_for(Thread &waiter, CpuNum busy, CpuMask const &except)
        -> ustl::Option<CpuNum>;

    /// The number of balance looks executed for |cpu|.
    [[nodiscard]]
    static auto num_steal_looks(CpuNum cpu) -> u64;

    /// The total number of threads pulled onto |cpu|.
    [[nodiscard]]
    static auto num_steals(CpuNum cpu) -> u64;

    /// Cumulative nanoseconds spent in steal_work() looks for |cpu|.
    [[nodiscard]]
    static auto steal_nanoseconds(CpuNum cpu) -> u64;

    /// Nanoseconds spent in the longest steal_work() look for |cpu|.
    [[nodiscard]]
    static auto longest_steal_nanoseconds(CpuNum cpu) -> u64;

  private:
    static auto pick_near(CpuNum from, CpuMask const &candidates) -> CpuNum;

    TimePoint<> m_next_balance{};
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_BALANCER_HPP
