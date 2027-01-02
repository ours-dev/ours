/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Pure work-stealing knob definitions and load-pulling budget arithmetic.
#ifndef SCHED_BALANCE_STEAL_BUDGET_HPP
#define SCHED_BALANCE_STEAL_BUDGET_HPP 1

#include <ours/types.hpp>

#include <string_view>

namespace sched_balance {
/// Upper bound on threads moved in one cross-CPU pull batch.
inline constexpr usize MAX_BATCH = 8;

/// Upper bound on waiting threads examined under a victim's run queue lock in one pull scan.
inline constexpr usize MAX_SCAN = 4 * MAX_BATCH;

/// Runtime-tunable work-stealing parameters (`kernel.sched.steal.<name>`).
enum class Knob : u32 {
    /// Whether CPUs look for threads to pull or wake idle peers (0 or 1).
    Enabled,
    /// Minimum runnable threads (including running) on an intra-node victim before pulling.
    MinRunnableSameNode,
    /// Minimum runnable threads (including running) on a cross-node victim before pulling.
    MinRunnableOtherNode,
    /// Maximum threads pulled in one look within a NUMA node.
    MaxBatchSameNode,
    /// Maximum threads pulled in one look across NUMA nodes.
    MaxBatchOtherNode,
    /// Minimum interval in milliseconds between periodic busy-CPU balance looks (0 disables).
    BalancePeriodMs,
};

/// Total number of work-stealing knobs.
inline constexpr usize NUM_KNOBS = 6;

/// Upper bound accepted for a runnable-count threshold knob.
inline constexpr usize MAX_MIN_RUNNABLE = 1024;

/// Lower bound accepted for a runnable-count threshold knob (running thread plus one waiter).
inline constexpr usize MIN_MIN_RUNNABLE = 2;

/// Static metadata and accepted range for one work-stealing knob.
struct KnobInfo {
    std::string_view name;
    usize default_value = 0;
    usize lowest = 0;
    usize highest = 0;
};

/// Metadata and accepted range of |knob|.
[[nodiscard]]
constexpr auto knob_info(Knob const knob) -> KnobInfo {
    switch (knob) {
        case Knob::Enabled:
            return {.name = "enabled", .default_value = 1, .lowest = 0, .highest = 1};
        case Knob::MinRunnableSameNode:
            return {.name = "min-runnable-same-node",
                    .default_value = 2,
                    .lowest = MIN_MIN_RUNNABLE,
                    .highest = MAX_MIN_RUNNABLE};
        case Knob::MinRunnableOtherNode:
            return {.name = "min-runnable-other-node",
                    .default_value = 3,
                    .lowest = MIN_MIN_RUNNABLE,
                    .highest = MAX_MIN_RUNNABLE};
        case Knob::MaxBatchSameNode:
            return {.name = "max-batch-same-node",
                    .default_value = 4,
                    .lowest = 1,
                    .highest = MAX_BATCH};
        case Knob::MaxBatchOtherNode:
            return {.name = "max-batch-other-node",
                    .default_value = 4,
                    .lowest = 1,
                    .highest = MAX_BATCH};
        case Knob::BalancePeriodMs:
            return {
                .name = "balance-period-ms", .default_value = 32, .lowest = 0, .highest = 10000};
    }
    return {.name = {}, .default_value = 0, .lowest = 1, .highest = 0};
}

/// Whether |value| falls within |knob|'s inclusive accepted range.
[[nodiscard]]
constexpr auto knob_accepts(Knob const knob, usize const value) -> bool {
    auto const info = knob_info(knob);
    return info.lowest <= value && value <= info.highest;
}

/// Looks up the knob named |name|.
///
/// Returns:
///   - true: |name| matched a knob and |knob| was updated.
///   - false: |name| did not match any knob and |knob| was left unchanged.
[[nodiscard]]
constexpr auto find_knob(std::string_view const name, Knob &knob) -> bool {
    for (usize i = 0; i < NUM_KNOBS; ++i) {
        auto const candidate = static_cast<Knob>(i);
        if (knob_info(candidate).name == name) {
            knob = candidate;
            return true;
        }
    }
    return false;
}

/// The runnable-threshold knob for a domain (|is_numa| selects cross-node vs intra-node).
[[nodiscard]]
constexpr auto min_runnable_knob(bool const is_numa) -> Knob {
    return is_numa ? Knob::MinRunnableOtherNode : Knob::MinRunnableSameNode;
}

/// The batch-limit knob for a domain (|is_numa| selects cross-node vs intra-node).
[[nodiscard]]
constexpr auto max_batch_knob(bool const is_numa) -> Knob {
    return is_numa ? Knob::MaxBatchOtherNode : Knob::MaxBatchSameNode;
}

/// The load |here| may pull from |busiest| toward |average| without crossing |average| on either
/// side.
template <typename Load>
[[nodiscard]]
constexpr auto pull_amount(Load const &here, Load const &busiest, Load const &average) -> Load {
    if (!(here < average) || !(average < busiest)) {
        return Load{};
    }
    auto const above = busiest - average;
    auto const below = average - here;
    if (above < below) {
        return above;
    }
    return below;
}

/// Load and batch accumulator deciding which offered waiting threads a pull takes from a victim.
template <typename Load>
class PullBudget {
  public:
    constexpr PullBudget(Load const &amount, usize const max_batch, bool const first_is_free,
                         Load const &gap = Load{})
        : m_left(amount), m_gap(gap), m_max_batch(max_batch), m_first_is_free(first_is_free) {
        if (m_max_batch < 1) {
            m_max_batch = 1;
        }
    }

    /// Whether a candidate thread of weight |load| is accepted into the pull batch.
    ///
    /// Behavior: an unaccepted thread is skipped so lighter threads behind it can still fit.
    [[nodiscard]]
    constexpr auto offer(Load const &load) -> bool {
        if (m_taken >= m_max_batch) {
            return false;
        }
        auto const first = m_taken == 0;
        if (!(first && m_first_is_free) && m_left < load && !(first && fits_the_gap(load))) {
            return false;
        }
        if (load < m_left) {
            m_left = m_left - load;
        } else {
            m_left = Load{};
        }
        m_taken += 1;
        return true;
    }

    /// Whether no further candidate thread can be accepted by this budget.
    [[nodiscard]]
    constexpr auto done() const -> bool {
        if (m_taken >= m_max_batch) {
            return true;
        }
        auto const spent = !(Load{} < m_left);
        return spent && (m_taken > 0 || (!m_first_is_free && !(Load{} < m_gap)));
    }

    /// The number of threads accepted so far.
    [[nodiscard]]
    constexpr auto taken() const -> usize {
        return m_taken;
    }

  private:
    /// Whether moving a thread of |load| lowers the busier of the two loads by at least a quarter of
    /// |load|.
    [[nodiscard]]
    constexpr auto fits_the_gap(Load const &load) const -> bool {
        // A thread as heavy as the gap would only swap which CPU is the busier. The quarter keeps a
        // light thread that is awake for a moment from tipping CPUs that are one thread apart.
        return !(m_gap < load + load / 4);
    }

    Load m_left;
    Load m_gap;
    usize m_max_batch;
    bool m_first_is_free;
    usize m_taken = 0;
};

} // namespace sched_balance

#endif // #ifndef SCHED_BALANCE_STEAL_BUDGET_HPP
