/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/scheduler_profiles.hpp>

#include <ffl/fixed.hpp>
#include <gtest/gtest.h>

namespace {
using ours::Microseconds;
using ours::Milliseconds;
using ours::Nanoseconds;
using ours::Seconds;
using ours::task::BaseProfile;
using ours::task::DeadlineDynamicState;
using ours::task::DeadlineParams;
using ours::task::DEFAULT_PRIORITY;
using ours::task::Discipline;
using ours::task::HIGHEST_PRIORITY;
using ours::task::LOWEST_PRIORITY;
using ours::task::MAX_DEADLINE_UTILIZATION;
using ours::task::priority_to_weight;
using ours::task::Profile;
using ours::task::SchedDuration;
using ours::task::SchedTime;
using ours::task::to_sched_duration;
using ours::task::Utilization;
using ours::task::Weight;

constexpr auto ns(i64 const count) -> SchedDuration {
    return to_sched_duration(Nanoseconds(count));
}

constexpr auto us(i64 const count) -> SchedDuration {
    return to_sched_duration(Microseconds(count));
}

constexpr auto ms(i64 const count) -> SchedDuration {
    return to_sched_duration(Milliseconds(count));
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands without trailing return type.

TEST(DeadlineParamsTest, ConstructsFromCapacityAndDeadlineWithSubNanosecondPrecision) {
    DeadlineParams const params{ms(1), ms(3)};
    EXPECT_TRUE(params.is_active());
    EXPECT_EQ(params.capacity, ms(1));
    EXPECT_EQ(params.deadline, ms(3));
    EXPECT_EQ(params.deadline * params.utilization, ms(1));
}

TEST(DeadlineParamsTest, ConstructsFromUtilizationAndDeadline) {
    auto const quarter = Utilization::from_ratio(1, 4);
    DeadlineParams const params{quarter, ms(8)};
    EXPECT_TRUE(params.is_active());
    EXPECT_EQ(params.utilization, quarter);
    EXPECT_EQ(params.deadline, ms(8));
    EXPECT_EQ(params.capacity, ms(2));
}

TEST(DeadlineParamsTest, ClampsTinyPositiveCapacityAboveZeroUtilization) {
    DeadlineParams const tiny{ns(1), to_sched_duration(Seconds(10))};
    EXPECT_TRUE(tiny.is_active());
    EXPECT_EQ(tiny.utilization, Utilization::epsilon());
    EXPECT_GE(tiny.capacity, ns(1));
}

TEST(DeadlineProfileTest, PureDeadlineBaseProfileInitializesEffectiveDeadline) {
    DeadlineParams const params{ms(2), ms(10)};
    Profile profile{BaseProfile{params}};

    EXPECT_EQ(profile.base.discipline, Discipline::Deadline);
    EXPECT_EQ(profile.base.weight, Weight{0});
    EXPECT_EQ(profile.effective.discipline, Discipline::Deadline);
    EXPECT_EQ(profile.effective.weight, Weight{0});
    EXPECT_EQ(profile.effective.deadline.capacity, ms(2));
    EXPECT_EQ(profile.effective.deadline.deadline, ms(10));
    EXPECT_EQ(profile.total_deadline_utilization(), params.utilization);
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
    EXPECT_FALSE(profile.effective.deadline.is_active());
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
    EXPECT_EQ(profile.total_deadline_utilization(),
              base_dl.utilization + waiter1.utilization + waiter2.utilization);
}

TEST(DeadlineProfileTest, NonInheritableBaseForwardsOnlyInheritedContribution) {
    DeadlineParams const base_dl{ms(2), ms(10)};
    DeadlineParams const upstream_dl{ms(1), ms(4)};
    Profile non_inheritable{BaseProfile{base_dl, false}};
    non_inheritable.inherited.inherited_weight = priority_to_weight(LOWEST_PRIORITY);
    non_inheritable.inherited.uncapped_utilization = upstream_dl.utilization;
    non_inheritable.inherited.min_deadline = upstream_dl.deadline;
    non_inheritable.recompute_effective_profile();

    auto const passed = non_inheritable.inheritable_profile();
    EXPECT_EQ(passed.inherited_weight, priority_to_weight(LOWEST_PRIORITY));
    EXPECT_EQ(passed.uncapped_utilization, upstream_dl.utilization);
    EXPECT_EQ(passed.min_deadline, ms(4));
}

TEST(DeadlineCbsMathTest, PeriodRolloverLeavesServiceLagInvariant) {
    DeadlineParams const params{ms(2), ms(10)}; // U = 0.2
    DeadlineDynamicState state{};
    state.reset(SchedTime{0}, params);
    EXPECT_EQ(state.lag_at(SchedTime{0}, params.utilization), SchedDuration{0});

    // Consume 2.5 ms across 2.5 ms of wall time (overrunning one period by 0.5 ms).
    auto const now = SchedTime{us(2'500).raw()};
    state.time_slice_ns -= us(2'500);
    auto const lag_before = state.lag_at(now, params.utilization);
    EXPECT_EQ(lag_before, -ms(2));

    EXPECT_TRUE(state.advance_exhausted(params));
    EXPECT_EQ(state.start_time, SchedTime{ms(10).raw()});
    EXPECT_EQ(state.finish_time, SchedTime{ms(20).raw()});
    EXPECT_EQ(state.time_slice_ns, us(1'500));
    EXPECT_EQ(state.lag_at(now, params.utilization), lag_before);
}

TEST(DeadlineCbsMathTest, MultiPeriodExhaustionRollsForwardInConstantTime) {
    DeadlineParams const params{ms(1), ms(5)}; // U = 0.2
    DeadlineDynamicState state{};
    state.reset(SchedTime{0}, params);

    // Overrun by 3.2 ms -> crosses 4 periods.
    auto const now = SchedTime{us(4'200).raw()};
    state.time_slice_ns -= us(4'200);
    auto const lag_before = state.lag_at(now, params.utilization);

    EXPECT_TRUE(state.advance_exhausted(params));
    EXPECT_GT(state.time_slice_ns, SchedDuration{0});
    EXPECT_LE(state.time_slice_ns, params.capacity);
    EXPECT_EQ(state.finish_time - state.start_time, params.deadline);
    EXPECT_EQ(state.lag_at(now, params.utilization), lag_before);
}

TEST(DeadlineCbsMathTest, CbsWakeupRulePreventsRapidSleepWakeAmplification) {
    DeadlineParams const params{ms(2), ms(10)}; // U = 0.2, virtual time after 1.5 ms exec = 7.5 ms
    DeadlineDynamicState state{};
    state.reset(SchedTime{0}, params);

    // Spend 1.5 ms in [0, 1.5 ms], then sleep and wake at t = 2.0 ms (before virtual time 7.5 ms).
    state.time_slice_ns -= us(1'500);
    state.activate_wakeup(SchedTime{ms(2).raw()}, params);
    EXPECT_EQ(state.finish_time, SchedTime{ms(10).raw()});
    EXPECT_EQ(state.time_slice_ns, us(500));

    // Waking at t = 8.0 ms (after virtual time 7.5 ms) grants a fresh [8 ms, 18 ms] period.
    state.activate_wakeup(SchedTime{ms(8).raw()}, params);
    EXPECT_EQ(state.start_time, SchedTime{ms(8).raw()});
    EXPECT_EQ(state.finish_time, SchedTime{ms(18).raw()});
    EXPECT_EQ(state.time_slice_ns, ms(2));
}

TEST(DeadlineCbsMathTest, YieldForfeitsAtMostOneActivePeriod) {
    DeadlineParams const params{ms(2), ms(10)};
    DeadlineDynamicState state{};
    state.reset(SchedTime{0}, params);
    state.time_slice_ns = us(400);

    // First yield at t = 1 ms forfeits [0, 10 ms] and enters [10 ms, 20 ms].
    EXPECT_TRUE(state.forfeit_slice(SchedTime{ms(1).raw()}, params));
    EXPECT_EQ(state.start_time, SchedTime{ms(10).raw()});
    EXPECT_EQ(state.finish_time, SchedTime{ms(20).raw()});
    EXPECT_EQ(state.time_slice_ns, ms(2));

    // Spend 0.6 ms in [1, 1.6 ms] and yield again: must not replenish or push past 20 ms.
    state.time_slice_ns -= us(600);
    EXPECT_FALSE(state.forfeit_slice(SchedTime{us(1'600).raw()}, params));
    EXPECT_EQ(state.finish_time, SchedTime{ms(20).raw()});
    EXPECT_EQ(state.time_slice_ns, us(1'400));
}

TEST(DeadlineCbsMathTest, JoinAndSplitConserveExactBudgetAcrossOwnerExecution) {
    // Two waiters W1 (U=0.3, D=10ms, C=3ms) and W2 (U=0.3, D=10ms, C=3ms) block on Normal owner O
    // at t=0. O runs 1ms in [0, 1ms] and releases. Total spent (1ms) + W1 left + W2 left == 6ms.
    DeadlineParams const w_params{ms(3), ms(10)};
    DeadlineDynamicState w1{};
    DeadlineDynamicState w2{};
    w1.reset(SchedTime{0}, w_params);
    w2.reset(SchedTime{0}, w_params);

    DeadlineParams const owner_params{w_params.utilization + w_params.utilization, ms(10)};
    DeadlineDynamicState owner{};
    auto const joined_lag = w1.lag_at(SchedTime{0}, w_params.utilization) +
                            w2.lag_at(SchedTime{0}, w_params.utilization);
    owner.reconstruct(SchedTime{0}, owner_params, w1.finish_time, joined_lag);
    EXPECT_EQ(owner.finish_time, SchedTime{ms(10).raw()});
    EXPECT_EQ(owner.time_slice_ns, ms(6));

    // Owner executes for 1 ms on CPU.
    auto const release_at = SchedTime{ms(1).raw()};
    owner.time_slice_ns -= ms(1);
    auto const owner_lag = owner.lag_at(release_at, owner_params.utilization);

    // Split W1 out first, then W2 gets the remainder.
    auto const w1_lag =
        DeadlineDynamicState::scale_lag(owner_lag, w_params.utilization, owner_params.utilization);
    auto const w2_lag = owner_lag - w1_lag;
    w1.reconstruct(release_at, w_params, w1.finish_time, w1_lag);
    w2.reconstruct(release_at, w_params, w2.finish_time, w2_lag);

    EXPECT_EQ(w1.time_slice_ns, us(2'500));
    EXPECT_EQ(w2.time_slice_ns, us(2'500));
    EXPECT_EQ(ms(1) + w1.time_slice_ns + w2.time_slice_ns, ms(6));
}

TEST(DeadlineCbsMathTest, MidPeriodBaseOverrideIntegratesPiecewiseUtilization) {
    // Start at t=0 with U=0.2 (C=2ms, D=10ms), run 1.5ms by t=2ms, then double to U=0.4 (C=4ms).
    // Integral of bandwidth over [0,2] at 0.2 + [2,10] at 0.4 is 0.4 + 3.2 = 3.6ms total budget,
    // so remaining slice after 1.5ms already spent is 2.1ms.
    DeadlineParams const old_params{ms(2), ms(10)};
    DeadlineParams const next_params{ms(4), ms(10)};
    DeadlineDynamicState state{};
    state.reset(SchedTime{0}, old_params);

    auto const override_at = SchedTime{ms(2).raw()};
    state.time_slice_ns -= us(1'500);
    auto const conserved_lag = state.lag_at(override_at, old_params.utilization);

    state.reconstruct(override_at, next_params, state.start_time + next_params.deadline,
                      conserved_lag);
    EXPECT_EQ(state.finish_time, SchedTime{ms(10).raw()});
    EXPECT_LE((state.time_slice_ns - us(2'100)).absolute(), ns(1));
}

// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
