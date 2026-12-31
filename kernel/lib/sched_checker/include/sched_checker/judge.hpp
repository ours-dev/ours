/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Pure verdict on a suspect: whether a CPU stayed idle while a thread waited on another.
#ifndef SCHED_CHECKER_JUDGE_HPP
#define SCHED_CHECKER_JUDGE_HPP 1

#include <ours/task/count_log.hpp>
#include <ours/types.hpp>

namespace sched_checker {
/// The fewest threads a CPU holds when one of them waits behind the one it runs.
inline constexpr usize COUNT_WITH_A_WAITER = 2;

/// What a suspect turned out to be once its window ended.
enum class Verdict : u32 {
    /// The state did not last.
    Dismissed,
    /// It lasted, though the stealing rules allowed the idle CPU to take a thread.
    Missed,
    /// It lasted, and the stealing rules forbid the take.
    AllowedByPolicy,
};

/// What is known of a suspect, an idle CPU and a crowded one, when its window ends.
struct Evidence {
    /// The idle CPU's thread counts across the window.
    ours::task::CountLog const &idle;
    /// The crowded CPU's thread counts across the window.
    ours::task::CountLog const &victim;
    /// Whether both CPUs are still active.
    bool both_active;
    /// Whether a thread that the idle CPU may run still waits on the crowded one.
    bool still_waiting;
    /// Whether CPUs look for threads to take.
    bool stealing;
    /// The fewest threads a CPU must hold for the idle one to take from it.
    usize min_runnable;

    /// The verdict on the suspect.
    ///
    /// Behavior: reads only the lowest and highest counts of the logs, so a log that filled up
    /// gives the same answer. The take counts as allowed only if the crowded CPU held
    /// |min_runnable| threads at every moment of the window.
    [[nodiscard]]
    auto verdict() const -> Verdict {
        auto const lasted = both_active && still_waiting && idle.highest() == 0 &&
                            victim.lowest() >= COUNT_WITH_A_WAITER;
        if (!lasted) {
            return Verdict::Dismissed;
        }
        if (stealing && victim.lowest() >= min_runnable) {
            return Verdict::Missed;
        }
        return Verdict::AllowedByPolicy;
    }
};
} // namespace sched_checker

#endif // #ifndef SCHED_CHECKER_JUDGE_HPP
