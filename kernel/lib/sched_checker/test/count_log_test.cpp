/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <gtest/gtest.h>
#include <sched_checker/count_log.hpp>

namespace {
using ours::Duration;
using ours::TimePoint;
using sched_checker::CountLog;

auto at(i64 const ns) -> TimePoint<> {
    return TimePoint<>{Duration{ns}};
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without a trailing return type.
TEST(CountLog, ANewLogIsBoundedByTheCountItBeganWith) {
    CountLog const log{2};

    EXPECT_EQ(log.lowest(), 2U);
    EXPECT_EQ(log.highest(), 2U);
    EXPECT_TRUE(log.entries().empty());
    EXPECT_EQ(log.num_dropped(), 0U);
}

TEST(CountLog, KeepsEachChangeInOrderWithItsTime) {
    CountLog log{1};

    log.record(at(10), 2);
    log.record(at(20), 3);

    ASSERT_EQ(log.entries().size(), 2U);
    EXPECT_EQ(log.entries()[0].at, at(10));
    EXPECT_EQ(log.entries()[0].count, 2U);
    EXPECT_EQ(log.entries()[1].at, at(20));
    EXPECT_EQ(log.entries()[1].count, 3U);
}

TEST(CountLog, TheBoundsRememberACountThatCameAndWent) {
    CountLog log{2};

    log.record(at(10), 1);
    log.record(at(20), 4);
    log.record(at(30), 2);

    EXPECT_EQ(log.lowest(), 1U);
    EXPECT_EQ(log.highest(), 4U);
}

TEST(CountLog, AFullLogKeepsTheEarliestAndItsBoundsStillMove) {
    CountLog log{5};
    for (usize i = 0; i < CountLog::CAPACITY; ++i) {
        log.record(at(static_cast<i64>(i)), 5);
    }

    log.record(at(1000), 0);
    log.record(at(1001), 9);

    ASSERT_EQ(log.entries().size(), CountLog::CAPACITY);
    EXPECT_EQ(log.entries().front().at, at(0));
    EXPECT_EQ(log.entries().back().count, 5U);
    EXPECT_EQ(log.num_dropped(), 2U);
    EXPECT_EQ(log.lowest(), 0U);
    EXPECT_EQ(log.highest(), 9U);
}

TEST(CountLog, ALogBegunAgainHoldsNothingOfTheLastWatch) {
    CountLog log{1};
    for (usize i = 0; i <= CountLog::CAPACITY; ++i) {
        log.record(at(static_cast<i64>(i)), 7);
    }

    log = CountLog{3};

    EXPECT_EQ(log.lowest(), 3U);
    EXPECT_EQ(log.highest(), 3U);
    EXPECT_TRUE(log.entries().empty());
    EXPECT_EQ(log.num_dropped(), 0U);
}

TEST(CountLog, ACopyHoldsWhatTheLogHeld) {
    CountLog log{2};
    log.record(at(10), 3);
    CountLog copy{9};
    copy.record(at(1), 8);

    copy = log;
    log.record(at(20), 0);

    EXPECT_EQ(copy.lowest(), 2U);
    EXPECT_EQ(copy.highest(), 3U);
    ASSERT_EQ(copy.entries().size(), 1U);
    EXPECT_EQ(copy.entries()[0].at, at(10));
    EXPECT_EQ(CountLog{copy}.entries().size(), 1U);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
