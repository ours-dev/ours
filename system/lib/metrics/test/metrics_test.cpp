/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/metrics.hpp>

#include <array>

#include <gtest/gtest.h>
#include <metrics/arena.hpp>
#include <metrics/sample_fold.hpp>

namespace {
using metrics::LabelView;
using metrics::MetricArena;
using metrics::MetricSpec;
using ours::Status;
using ours::metrics::FixedString;
using ours::metrics::MetricKind;
using ours::metrics::MetricUnit;
using ours::metrics::SummarySample;

TEST(FixedStringTest, PreservesValueSemanticsAndBounds) {
    constexpr auto s = FixedString<16>::from("sched.steals");
    static_assert(s.view() == "sched.steals");
    static_assert(s.is_terminated());
    static_assert(!s.empty());
    static_assert(FixedString<16>::try_from("0123456789abcde"));
    static_assert(!FixedString<16>::try_from("0123456789abcdef"));
    EXPECT_EQ(s, FixedString<16>::from("sched.steals"));
    EXPECT_LT(FixedString<16>::from("alpha"), FixedString<16>::from("beta"));
}

TEST(MetricArenaTest, RegistersTypedHandlesAndTracksGeneration) {
    MetricArena<8, 8, 4> arena;
    constexpr std::array<LabelView, 1> labels{LabelView{"dev", "nvme0"}};

    auto counter = arena.register_counter(
        MetricSpec{.name = "io.reads", .unit = MetricUnit::Count, .labels = labels});
    ASSERT_TRUE(counter.is_ok());
    EXPECT_EQ(arena.generation(), 1u);

    auto gauge = arena.register_gauge(MetricSpec{.name = "mem.used", .unit = MetricUnit::Bytes});
    ASSERT_TRUE(gauge.is_ok());
    EXPECT_EQ(arena.generation(), 2u);

    auto summary =
        arena.register_summary(MetricSpec{.name = "io.latency", .unit = MetricUnit::Nanoseconds});
    ASSERT_TRUE(summary.is_ok());
    EXPECT_EQ(arena.generation(), 3u);

    counter->add(5);
    counter->add(-3); // Monotonic counter ignores negative deltas.
    counter->increment();
    EXPECT_EQ(counter->load(), 6);

    gauge->set(1024);
    gauge->add(-256);
    EXPECT_EQ(gauge->load(), 768);

    EXPECT_FALSE(summary->snapshot().has_observations());
    summary->observe(-10);
    summary->observe(-3);
    auto const snap = summary->snapshot();
    EXPECT_EQ(snap, (SummarySample{.count = 2, .sum = -13, .min = -10, .max = -3}));

    auto const desc = arena.find("io.reads");
    ASSERT_TRUE(desc.is_some());
    EXPECT_EQ(desc->kind, MetricKind::Counter);
    EXPECT_EQ(desc->label_count, 1u);
    EXPECT_EQ(desc->labels[0].key.view(), "dev");
    EXPECT_EQ(desc->labels[0].value.view(), "nvme0");
}

TEST(MetricArenaTest, RejectsInvalidAndDuplicateSpecs) {
    MetricArena<2, 2, 2> arena;
    EXPECT_EQ(arena.register_counter(MetricSpec{.name = ""}).unwrap_err(), Status::InvArgs);
    EXPECT_TRUE(arena.register_counter(MetricSpec{.name = "a"}).is_ok());
    EXPECT_EQ(arena.register_counter(MetricSpec{.name = "a"}).unwrap_err(), Status::AlreadyExists);
    EXPECT_TRUE(arena.register_gauge(MetricSpec{.name = "b"}).is_ok());
    EXPECT_EQ(arena.register_summary(MetricSpec{.name = "c"}).unwrap_err(), Status::NoResource);
}

TEST(SampleFoldTest, FoldsRealZeroAndNegativeSummariesCorrectly) {
    std::array<SummarySample, 3> shards{
        SummarySample{},
        SummarySample{.count = 1, .sum = 0, .min = 0, .max = 0},
        SummarySample{.count = 2, .sum = -6, .min = -4, .max = -2},
    };
    auto const merged = metrics::fold_summary(shards);
    EXPECT_EQ(merged, (SummarySample{.count = 3, .sum = -6, .min = -4, .max = 0}));
}
} // namespace
