/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <gtest/gtest.h>
#include <sched_checker/judge.hpp>

namespace {
using sched_checker::CountLog;
using sched_checker::Evidence;
using sched_checker::Verdict;

constexpr usize MIN_RUNNABLE = 3;

/// The log of a window in which the count went from |begin| through each of |counts|.
template <typename... Counts>
auto window(usize const begin, Counts const... counts) -> CountLog {
    CountLog log{begin};
    (log.record({}, static_cast<usize>(counts)), ...);
    return log;
}

/// The verdict on two CPUs that stayed as the logs say, with a thread still waiting, both active and
/// stealing on.
auto verdict_of(CountLog const &idle, CountLog const &victim) -> Verdict {
    return Evidence{.idle = idle,
                    .victim = victim,
                    .both_active = true,
                    .still_waiting = true,
                    .stealing = true,
                    .min_runnable = MIN_RUNNABLE}
        .verdict();
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without a trailing return type.
TEST(Judge, ATakeTheRulesAllowedThroughTheWindowWasMissed) {
    EXPECT_EQ(verdict_of(window(0), window(3)), Verdict::Missed);
    EXPECT_EQ(verdict_of(window(0), window(3, 4, 3)), Verdict::Missed);
}

TEST(Judge, DismissedWhenTheIdleCpuRanSomethingInTheWindow) {
    EXPECT_EQ(verdict_of(window(0, 1, 0), window(3)), Verdict::Dismissed);
}

TEST(Judge, DismissedWhenTheOtherCpuHadNothingWaitingAtSomeMoment) {
    EXPECT_EQ(verdict_of(window(0), window(3, 1, 3)), Verdict::Dismissed);
}

TEST(Judge, DismissedByAChangeAFullLogDropped) {
    CountLog victim{3};
    for (usize i = 0; i < CountLog::CAPACITY; ++i) {
        victim.record({}, 3);
    }
    victim.record({}, 1);
    victim.record({}, 3);

    EXPECT_EQ(verdict_of(window(0), victim), Verdict::Dismissed);
}

TEST(Judge, DismissedWhenACpuIsNoLongerActive) {
    auto const idle = window(0);
    auto const victim = window(3);
    Evidence const evidence{.idle = idle,
                            .victim = victim,
                            .both_active = false,
                            .still_waiting = true,
                            .stealing = true,
                            .min_runnable = MIN_RUNNABLE};

    EXPECT_EQ(evidence.verdict(), Verdict::Dismissed);
}

TEST(Judge, DismissedWhenNoWaitingThreadMayMoveAtTheEnd) {
    auto const idle = window(0);
    auto const victim = window(3);
    Evidence const evidence{.idle = idle,
                            .victim = victim,
                            .both_active = true,
                            .still_waiting = false,
                            .stealing = true,
                            .min_runnable = MIN_RUNNABLE};

    EXPECT_EQ(evidence.verdict(), Verdict::Dismissed);
}

TEST(Judge, AllowedByPolicyBelowTheStealThreshold) {
    EXPECT_EQ(verdict_of(window(0), window(2)), Verdict::AllowedByPolicy);
}

TEST(Judge, AllowedByPolicyWhenTheCountFellBelowTheThresholdInTheWindow) {
    EXPECT_EQ(verdict_of(window(0), window(3, 2, 3)), Verdict::AllowedByPolicy);
}

TEST(Judge, AllowedByPolicyWhenStealingIsOff) {
    auto const idle = window(0);
    auto const victim = window(8);
    Evidence const evidence{.idle = idle,
                            .victim = victim,
                            .both_active = true,
                            .still_waiting = true,
                            .stealing = false,
                            .min_runnable = MIN_RUNNABLE};

    EXPECT_EQ(evidence.verdict(), Verdict::AllowedByPolicy);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
