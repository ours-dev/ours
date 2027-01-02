/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/scheduler_profiles.hpp>

#include <ffl/fixed.hpp>
#include <gtest/gtest.h>
#include <kernel/kernel/task/sched/deadline_cbs.hpp>

namespace {
using ours::Milliseconds;
using ours::Nanoseconds;
using ours::Seconds;
using ours::task::BaseProfile;
using ours::task::DeadlineDynamicState;
using ours::task::DeadlineParams;
using ours::task::DEFAULT_PRIORITY;
using ours::task::DisciplineKind;
using ours::task::EffectiveProfile;
using ours::task::HIGHEST_PRIORITY;
using ours::task::MAX_DEADLINE_UTILIZATION;
using ours::task::priority_to_weight;
using ours::task::Profile;
using ours::task::SchedDuration;
using ours::task::SchedTime;
using ours::task::to_sched_duration;
using ours::task::Utilization;
using ours::task::Weight;
using ours::task::sched::cbs_base_changed;
using ours::task::sched::cbs_edge_joined;
using ours::task::sched::cbs_edge_split;
using ours::task::sched::cbs_lag_at;
using ours::task::sched::cbs_upstream_changed;
using ours::task::sched::read_thread_cbs;
using ours::task::sched::reconstruct_cbs;
using ours::task::sched::scale_lag;
using ours::task::sched::SinkSnapshot;

constexpr auto ns(i64 const count) -> SchedDuration {
    return to_sched_duration(Nanoseconds(count));
}

constexpr auto ms(i64 const count) -> SchedDuration {
    return to_sched_duration(Milliseconds(count));
}

constexpr auto t_ms(i64 const count) -> SchedTime {
    return SchedTime{ms(count).raw()};
}

constexpr auto make_deadline_ep(SchedDuration const cap, SchedDuration const dl)
    -> EffectiveProfile {
    return EffectiveProfile{BaseProfile{DeadlineParams{cap, dl}}};
}

constexpr auto make_normal_ep(i32 const prio = static_cast<i32>(DEFAULT_PRIORITY))
    -> EffectiveProfile {
    return EffectiveProfile{BaseProfile{prio}};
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

    EXPECT_EQ(profile.base.discipline, DisciplineKind::Deadline);
    EXPECT_EQ(profile.base.weight, Weight{0});
    EXPECT_EQ(profile.effective.discipline, DisciplineKind::Deadline);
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

    EXPECT_EQ(profile.effective.discipline, DisciplineKind::Deadline);
    EXPECT_EQ(profile.effective.weight, own_weight + waiter_weight);
    EXPECT_EQ(profile.effective.deadline.deadline, ms(8));
    EXPECT_EQ(profile.effective.deadline.capacity, ms(2));

    // Drop the deadline waiter while the normal waiter still remains.
    profile.inherited.uncapped_utilization = Utilization{0};
    profile.inherited.min_deadline = SchedDuration::max();
    profile.recompute_effective_profile();

    EXPECT_EQ(profile.effective.discipline, DisciplineKind::Normal);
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

    EXPECT_EQ(profile.effective.discipline, DisciplineKind::Deadline);
    EXPECT_EQ(profile.effective.deadline.utilization, MAX_DEADLINE_UTILIZATION);
    EXPECT_EQ(profile.effective.deadline.deadline, ms(8));
    EXPECT_EQ(profile.effective.deadline.capacity, ms(8));
    EXPECT_EQ(profile.effective.uncapped_utilization,
              base_dl.utilization + waiter1.utilization + waiter2.utilization);
}

TEST(DeadlineCbsTest, LagIsInvariantAcrossPeriodRolloverAndClampedInReconstruct) {
    DeadlineParams const p{ms(4), ms(20)}; // U = 0.2
    DeadlineDynamicState const s0{t_ms(100), t_ms(120), ms(3)};
    DeadlineDynamicState const s1{t_ms(120), t_ms(140), ms(7)};
    auto const at = t_ms(105);

    EXPECT_EQ(cbs_lag_at(s0, at, p.utilization), cbs_lag_at(s1, at, p.utilization));

    // Extreme negative lag clamps to -2*C and reconstructs valid (0 < slice <= C, finish-start==D).
    DeadlineDynamicState dl{};
    reconstruct_cbs(dl, at, p.utilization, p.deadline, t_ms(120), ms(-50));
    EXPECT_EQ(dl.finish_time - dl.start_time, p.deadline);
    EXPECT_GT(dl.time_slice_ns.raw(), 0);
    EXPECT_LE(dl.time_slice_ns.raw(), p.capacity.raw());
    EXPECT_EQ(cbs_lag_at(dl, at, p.utilization), -(p.capacity * i64{2}));

    // Extreme positive lag clamps to +C and pulls finish_time earlier with full slice.
    reconstruct_cbs(dl, at, p.utilization, p.deadline, t_ms(120), ms(50));
    EXPECT_EQ(dl.finish_time - dl.start_time, p.deadline);
    EXPECT_EQ(dl.time_slice_ns, p.capacity);
    EXPECT_EQ(cbs_lag_at(dl, at, p.utilization), p.capacity);
}

TEST(DeadlineCbsTest, BaseProfileChangeConservesLagAndDemotionClearsState) {
    auto const old_ep = make_deadline_ep(ms(4), ms(20)); // U = 0.2
    auto const new_ep = make_deadline_ep(ms(2), ms(10)); // U = 0.2
    auto const at = t_ms(106);

    // After 6ms with 1.5ms remaining slice: lag = 1.5ms - 14ms*0.2 = -1.3ms.
    DeadlineDynamicState dl{t_ms(100), t_ms(120), to_sched_duration(Nanoseconds(1'500'000))};
    auto const lag_before = cbs_lag_at(dl, at, old_ep.deadline.utilization);

    cbs_base_changed(dl, old_ep, new_ep, at, /*was_active=*/true, /*is_sink=*/true);
    EXPECT_EQ(dl.finish_time - dl.start_time, new_ep.deadline.deadline);
    EXPECT_GT(dl.time_slice_ns.raw(), 0);
    EXPECT_LE(dl.time_slice_ns.raw(), new_ep.deadline.capacity.raw());
    EXPECT_EQ(cbs_lag_at(dl, at, new_ep.deadline.utilization), lag_before);

    // Demoting to Normal clears dynamic state completely.
    cbs_base_changed(dl, new_ep, make_normal_ep(), at, /*was_active=*/true, /*is_sink=*/true);
    EXPECT_EQ(dl, DeadlineDynamicState{});
}

TEST(DeadlineCbsTest, JoinMergesLagAndEarliestDeadlineAndHintFinishWorksWithoutUpstream) {
    auto const normal_ep = make_normal_ep();
    auto const w_ep = make_deadline_ep(ms(4), ms(20)); // U = 0.2
    auto const at = t_ms(105);

    // Waiter has 2ms left out of 4ms with finish=120 -> lag = 2 - 15*0.2 = -1ms.
    DeadlineDynamicState waiter_dl{t_ms(100), t_ms(120), ms(2)};
    auto const up_snap = read_thread_cbs(waiter_dl, w_ep, at, /*was_active=*/true);

    // Normal owner promoted to Deadline inherits waiter's exact lag and urgent finish_time.
    DeadlineDynamicState owner_dl{};
    cbs_edge_joined(owner_dl, normal_ep, w_ep, at, /*was_active=*/true, /*is_sink=*/true, up_snap);
    EXPECT_EQ(owner_dl.finish_time, t_ms(120));
    EXPECT_EQ(owner_dl.time_slice_ns, ms(2));
    EXPECT_EQ(cbs_lag_at(owner_dl, at, w_ep.deadline.utilization), up_snap.lag);

    // Claiming a non-empty queue with no upstream thread uses hint_finish and zero lag.
    DeadlineDynamicState late_owner_dl{};
    auto const hint = SinkSnapshot{.lag = SchedDuration{0}, .finish = t_ms(115)};
    cbs_edge_joined(late_owner_dl, normal_ep, w_ep, at, /*was_active=*/true, /*is_sink=*/true,
                    hint);
    EXPECT_EQ(late_owner_dl.finish_time, t_ms(115));
    EXPECT_EQ(late_owner_dl.time_slice_ns, ms(2)); // (115 - 105) * 0.2 = 2ms
    EXPECT_EQ(cbs_lag_at(late_owner_dl, at, w_ep.deadline.utilization), SchedDuration{0});
}

TEST(DeadlineCbsTest, SplitConservesBurnedLagToWaiterAndRetainsProportionalShare) {
    // Owner (U=0.2, D=20ms) + Waiter (U=0.2, D=10ms) -> combined U=0.4, D=10ms, C=4ms.
    auto const owner_base = make_deadline_ep(ms(4), ms(20));
    auto const waiter_ep = make_deadline_ep(ms(2), ms(10));
    Profile combined{BaseProfile{owner_base.deadline}};
    combined.inherited.uncapped_utilization = waiter_ep.deadline.utilization;
    combined.inherited.min_deadline = waiter_ep.deadline.deadline;
    combined.recompute_effective_profile();

    auto const at = t_ms(204);
    // Owner burned 3ms of the 4ms slice -> slice = 1ms, finish = 210ms, total lag = 1 - 6*0.4 = -1.4ms.
    DeadlineDynamicState owner_dl{t_ms(200), t_ms(210), ms(1)};
    DeadlineDynamicState waiter_dl{t_ms(200), t_ms(210), ms(2)};
    auto const total_lag = cbs_lag_at(owner_dl, at, combined.effective.deadline.utilization);

    cbs_edge_split(owner_dl, combined.effective, owner_base, at, /*was_active=*/true,
                   /*is_sink=*/true, &waiter_dl, &waiter_ep);

    auto const owner_lag = cbs_lag_at(owner_dl, at, owner_base.deadline.utilization);
    auto const waiter_lag = cbs_lag_at(waiter_dl, at, waiter_ep.deadline.utilization);
    EXPECT_EQ(owner_lag + waiter_lag, total_lag);
    EXPECT_EQ(waiter_lag, scale_lag(total_lag, waiter_ep.deadline.utilization,
                                    combined.effective.uncapped_utilization));

    // When owner drops a non-empty queue with no upstream thread, owner still retains only its
    // own proportional share of lag (no phantom debt or windfall).
    DeadlineDynamicState drop_owner_dl{t_ms(200), t_ms(210), ms(1)};
    cbs_edge_split(drop_owner_dl, combined.effective, owner_base, at, /*was_active=*/true,
                   /*is_sink=*/true, nullptr, nullptr);
    EXPECT_EQ(cbs_lag_at(drop_owner_dl, at, owner_base.deadline.utilization), owner_lag);
}

TEST(DeadlineCbsTest, IntermediateThreadClampsFinishWithoutTouchingSlice) {
    auto const old_ep = make_deadline_ep(ms(2), ms(20));
    auto const new_ep = make_deadline_ep(ms(4), ms(10));
    auto const at = t_ms(300);

    DeadlineDynamicState dl{t_ms(295), t_ms(315), ms(1)};
    cbs_upstream_changed(dl, old_ep, new_ep, at, /*was_active=*/false, /*is_sink=*/false,
                         t_ms(308));
    EXPECT_EQ(dl.finish_time, t_ms(308));
    EXPECT_EQ(dl.start_time, t_ms(298));
    EXPECT_EQ(dl.time_slice_ns, ms(1));

    // Demoting an intermediate node clears its dynamic state.
    cbs_edge_split(dl, new_ep, make_normal_ep(), at, /*was_active=*/false, /*is_sink=*/false,
                   nullptr, nullptr);
    EXPECT_EQ(dl, DeadlineDynamicState{});
}

// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
