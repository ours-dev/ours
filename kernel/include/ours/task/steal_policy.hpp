/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Runtime work-stealing policy storage backed by relaxed atomics.
#ifndef OURS_TASK_STEAL_POLICY_HPP
#define OURS_TASK_STEAL_POLICY_HPP 1

#include <ours/chrono.hpp>
#include <ours/types.hpp>

#include <sched_balance/steal_budget.hpp>
#include <sched_domain/sched_domain.hpp>

namespace ours::task {
using sched_balance::find_knob;
using sched_balance::Knob;
using sched_balance::knob_accepts;
using sched_balance::knob_info;
using sched_balance::KnobInfo;
using sched_balance::MAX_BATCH;
using sched_balance::max_batch_knob;
using sched_balance::MAX_MIN_RUNNABLE;
using sched_balance::MAX_SCAN;
using sched_balance::MIN_MIN_RUNNABLE;
using sched_balance::min_runnable_knob;
using sched_balance::NUM_KNOBS;
using sched_balance::pull_amount;
using sched_balance::PullBudget;

/// Runtime values of the work-stealing knobs (`kernel.sched.steal.<name>`).
///
/// Initialized at InitLevel::Threading from boot options and adjustable via `steal.policy`. Each
/// knob is stored as an independent relaxed atomic word within its validated range.
class StealPolicy {
  public:
    /// The current value of |knob|.
    [[nodiscard]]
    static auto get(Knob knob) -> usize;

    /// Updates |knob| to |value| when accepted by its range.
    ///
    /// Returns:
    ///   - true: |value| was in range and stored.
    ///   - false: |value| was out of range and nothing changed.
    [[nodiscard]]
    static auto set(Knob knob, usize value) -> bool;

    /// Whether cross-CPU work pulling and idle-peer wakeups are enabled.
    [[nodiscard]]
    static auto enabled() -> bool {
        return 0 != get(Knob::Enabled);
    }

    /// Minimum runnable threads a victim in |is_numa| domain must hold before pulling from it.
    [[nodiscard]]
    static auto min_runnable(bool const is_numa) -> usize {
        return get(min_runnable_knob(is_numa));
    }

    /// Minimum runnable threads a victim in |domain| must hold before pulling from it.
    [[nodiscard]]
    static auto min_runnable(sched_domain::SchedDomain const &domain) -> usize {
        return min_runnable(domain.has_flag(sched_domain::DomainFlags::Numa));
    }

    /// Minimum period between periodic balance looks on a busy CPU, or zero when disabled.
    [[nodiscard]]
    static auto balance_period() -> Milliseconds {
        return Milliseconds(get(Knob::BalancePeriodMs));
    }

    /// Maximum threads pulled in one look across |is_numa| domain.
    [[nodiscard]]
    static auto max_batch(bool const is_numa) -> usize {
        return get(max_batch_knob(is_numa));
    }

    /// Maximum threads pulled in one look across |domain|.
    [[nodiscard]]
    static auto max_batch(sched_domain::SchedDomain const &domain) -> usize {
        return max_batch(domain.has_flag(sched_domain::DomainFlags::Numa));
    }
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_STEAL_POLICY_HPP
