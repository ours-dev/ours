/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/scheduler_profiles.hpp>

#include <ffl/fixed.hpp>
#include <gtest/gtest.h>

namespace {
using ours::Milliseconds;
using ours::Nanoseconds;
using ours::Seconds;
using ours::task::BaseProfile;
using ours::task::DeadlineParams;
using ours::task::DEFAULT_PRIORITY;
using ours::task::Discipline;
using ours::task::HIGHEST_PRIORITY;
using ours::task::MAX_DEADLINE_UTILIZATION;
using ours::task::priority_to_weight;
using ours::task::Profile;
using ours::task::SchedDuration;
using ours::task::to_sched_duration;
using ours::task::Utilization;
using ours::task::Weight;

constexpr auto ns(i64 const count) -> SchedDuration {
    return to_sched_duration(Nanoseconds(count));
}

constexpr auto ms(i64 const count) -> SchedDuration {
    return to_sched_duration(Milliseconds(count));
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands without trailing return type.

TEST(DeadlineParamsTest, ConstructsFromCapacityAndDeadlineWithSubNanosecondPrecision) {
    DeadlineParams const params{ms(1), ms(3)};
    EXPECT_GT(params.utilization, Utilization{0});
    EXPECT_EQ(params.capacity, ms(1));
    EXPECT_EQ(params.deadline, ms(3));
    EXPECT_EQ(params.deadline * params.utilization, ms(1));
}

TEST(DeadlineParamsTest, ConstructsFromUtilizationAndDeadline) {
    auto const quarter = Utilization::from_ratio(1, 4);
    DeadlineParams const params{quarter, ms(8)};
    EXPECT_GT(params.utilization, Utilization{0});
    EXPECT_EQ(params.utilization, quarter);
    EXPECT_EQ(params.deadline, ms(8));
    EXPECT_EQ(params.capacity, ms(2));
}

TEST(DeadlineParamsTest, ClampsTinyPositiveCapacityAboveZeroUtilization) {
    DeadlineParams const tiny{ns(1), to_sched_duration(Seconds(10))};
    EXPECT_GT(tiny.utilization, Utilization{0});
    EXPECT_EQ(tiny.utilization, Utilization::epsilon());
    EXPECT_GE(tiny.capacity, ns(1));
}

TEST(DeadlineProfileTest, PureDeadlineBaseProfileInitializesEffectiveDeadline) {
    DeadlineParams const params{ms(2), ms(10)};
    Profile const profile{BaseProfile{params}};

    EXPECT_EQ(profile.base.discipline, Discipline::Deadline);
    EXPECT_EQ(profile.base.weight, Weight{0});
    EXPECT_EQ(profile.effective.discipline, Discipline::Deadline);
    EXPECT_EQ(profile.effective.weight, Weight{0});
    EXPECT_EQ(profile.effective.deadline.capacity, ms(2));
    EXPECT_EQ(profile.effective.deadline.deadline, ms(10));
    EXPECT_EQ(profile.effective.uncapped_utilization, params.utilization);
}

TEST(DeadlineProfileTest, NormalThreadPromotesToDeadlineOnInheritanceAndDemotesCleanly) {
    auto const own_weight = priority_to_weight(DEFAULT_PRIORITY);
    auto const waiter_weight = priority_to_weight(HIGHEST_PRIORITY);
    DeadlineParams const waiter_dl{ms(2), ms(8)};

    Profile profile{BaseProfile{static_cast<i32>(DEFAULT_PRIORITY)}};
    profile.inherited.inherited_weight = waiter_weight;
    profile.inherited.uncapped_utilization = waiter_dl.utilization;
    profile.inherited.min_deadline = waiter_dl.deadline;
    profile.recompute_effective_profile();

    EXPECT_EQ(profile.effective.discipline, Discipline::Deadline);
    EXPECT_EQ(profile.effective.weight, own_weight + waiter_weight);
    EXPECT_EQ(profile.effective.deadline.deadline, ms(8));
    EXPECT_EQ(profile.effective.deadline.capacity, ms(2));

    // Drop the deadline waiter while the normal waiter still remains.
    profile.inherited.uncapped_utilization = Utilization{0};
    profile.inherited.min_deadline = SchedDuration::max();
    profile.recompute_effective_profile();

    EXPECT_EQ(profile.effective.discipline, Discipline::Normal);
    EXPECT_EQ(profile.effective.deadline.utilization, Utilization{0});
    EXPECT_EQ(profile.effective.weight, own_weight + waiter_weight);
}

TEST(DeadlineProfileTest, CapsEffectiveUtilizationAtOneWhilePreservingUncappedTotal) {
    DeadlineParams const base_dl{ms(6), ms(20)}; // U = 0.3
    DeadlineParams const waiter1{ms(6), ms(10)}; // U = 0.6
    DeadlineParams const waiter2{ms(4), ms(8)};  // U = 0.5

    Profile profile{BaseProfile{base_dl}};
    profile.inherited.uncapped_utilization = waiter1.utilization + waiter2.utilization;
    profile.inherited.min_deadline = ms(8);
    profile.recompute_effective_profile();

    EXPECT_EQ(profile.effective.discipline, Discipline::Deadline);
    EXPECT_EQ(profile.effective.deadline.utilization, MAX_DEADLINE_UTILIZATION);
    EXPECT_EQ(profile.effective.deadline.deadline, ms(8));
    EXPECT_EQ(profile.effective.deadline.capacity, ms(8));
    EXPECT_EQ(profile.effective.uncapped_utilization,
              base_dl.utilization + waiter1.utilization + waiter2.utilization);
}

// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
