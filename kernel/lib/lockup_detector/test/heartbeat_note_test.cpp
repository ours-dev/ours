/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

// The check a CPU makes of another CPU's heartbeat once a second: when a
// target counts as stuck, and what resets the count.

#include <lockup_detector/heartbeat_note.hpp>

#include <gtest/gtest.h>

namespace {
using lockup_detector::HeartbeatNote;

constexpr auto THRESHOLD = u32{10};

TEST(HeartbeatNote, ATargetThatBeatsIsNeverStuck) {
    auto note = HeartbeatNote{};
    for (auto heartbeat = u64{1}; heartbeat <= 100; ++heartbeat) {
        EXPECT_FALSE(note.check(heartbeat * 100, THRESHOLD));
        EXPECT_EQ(note.unchanged(), 0u);
    }
}

TEST(HeartbeatNote, StuckOnTheThresholdsCheckWithoutABeat) {
    auto note = HeartbeatNote{};
    EXPECT_FALSE(note.check(42, THRESHOLD));
    for (auto check = u32{1}; check < THRESHOLD; ++check) {
        EXPECT_FALSE(note.check(42, THRESHOLD)) << "check " << check;
        EXPECT_EQ(note.unchanged(), check);
    }
    EXPECT_TRUE(note.check(42, THRESHOLD));
    EXPECT_EQ(note.unchanged(), THRESHOLD);
}

TEST(HeartbeatNote, OneBeatStartsTheCountOver) {
    auto note = HeartbeatNote{};
    EXPECT_FALSE(note.check(7, THRESHOLD));
    for (auto check = u32{1}; check < THRESHOLD; ++check) {
        EXPECT_FALSE(note.check(7, THRESHOLD));
    }
    EXPECT_FALSE(note.check(8, THRESHOLD));
    EXPECT_EQ(note.unchanged(), 0u);
    for (auto check = u32{1}; check < THRESHOLD; ++check) {
        EXPECT_FALSE(note.check(8, THRESHOLD));
    }
    EXPECT_TRUE(note.check(8, THRESHOLD));
}

// A target that keeps leaving before its timer beats has one beat for each
// return. The checks of one stay count, and those of different stays do not
// add up; one that comes back and then stops is found like any other.
TEST(HeartbeatNote, ChecksOfDifferentStaysOnlineDoNotAddUp) {
    auto note = HeartbeatNote{};
    auto heartbeat = u64{1};
    for (auto stay = u32{0}; stay < 3 * THRESHOLD; ++stay) {
        ++heartbeat;
        EXPECT_FALSE(note.check(heartbeat, THRESHOLD));
        EXPECT_FALSE(note.check(heartbeat, THRESHOLD));
        EXPECT_EQ(note.unchanged(), 1u);
    }
    for (auto check = u32{2}; check < THRESHOLD; ++check) {
        EXPECT_FALSE(note.check(heartbeat, THRESHOLD));
    }
    EXPECT_TRUE(note.check(heartbeat, THRESHOLD));
}

TEST(HeartbeatNote, ATargetThatNeverBeatIsNotCounted) {
    auto note = HeartbeatNote{};
    for (auto check = u32{0}; check < 3 * THRESHOLD; ++check) {
        EXPECT_FALSE(note.check(0, THRESHOLD));
    }
    EXPECT_EQ(note.unchanged(), 0u);
}

TEST(HeartbeatNote, ThresholdZeroNeverFindsOne) {
    auto note = HeartbeatNote{};
    for (auto check = u32{0}; check < 3 * THRESHOLD; ++check) {
        EXPECT_FALSE(note.check(5, 0));
    }
    EXPECT_EQ(note.unchanged(), 3 * THRESHOLD - 1);
}

TEST(HeartbeatNote, MostUnchangedKeepsTheLongestRunAfterABeat) {
    auto note = HeartbeatNote{};
    EXPECT_FALSE(note.check(10, THRESHOLD));
    EXPECT_EQ(note.most_unchanged(), 0u);
    EXPECT_FALSE(note.check(10, THRESHOLD));
    EXPECT_FALSE(note.check(10, THRESHOLD));
    EXPECT_FALSE(note.check(10, THRESHOLD));
    EXPECT_EQ(note.most_unchanged(), 3u);
    EXPECT_FALSE(note.check(11, THRESHOLD));
    EXPECT_FALSE(note.check(11, THRESHOLD));
    EXPECT_EQ(note.unchanged(), 1u);
    EXPECT_EQ(note.most_unchanged(), 3u);
}

TEST(HeartbeatNote, FewestBeatsWaitsForTwoChecksOfABeatingTarget) {
    auto note = HeartbeatNote{};
    EXPECT_FALSE(note.check(0, THRESHOLD));
    EXPECT_TRUE(note.fewest_beats().is_none());
    // Every beat since the target's heartbeat began, not one check's worth.
    EXPECT_FALSE(note.check(5000, THRESHOLD));
    EXPECT_TRUE(note.fewest_beats().is_none());
    EXPECT_FALSE(note.check(5100, THRESHOLD));
    ASSERT_TRUE(note.fewest_beats().is_some());
    EXPECT_EQ(note.fewest_beats().value(), 100u);
}

TEST(HeartbeatNote, FewestBeatsKeepsTheLeanestCheck) {
    auto note = HeartbeatNote{};
    EXPECT_FALSE(note.check(1000, THRESHOLD));
    EXPECT_FALSE(note.check(1100, THRESHOLD));
    EXPECT_FALSE(note.check(1137, THRESHOLD));
    EXPECT_FALSE(note.check(1237, THRESHOLD));
    EXPECT_EQ(note.fewest_beats().value(), 37u);
    EXPECT_EQ(note.most_unchanged(), 0u);
    EXPECT_FALSE(note.check(1237, THRESHOLD));
    EXPECT_EQ(note.fewest_beats().value(), 0u);
    EXPECT_EQ(note.most_unchanged(), 1u);
}

TEST(HeartbeatNote, StaysStuckPastTheThreshold) {
    auto note = HeartbeatNote{};
    EXPECT_FALSE(note.check(3, 2));
    EXPECT_FALSE(note.check(3, 2));
    EXPECT_TRUE(note.check(3, 2));
    EXPECT_TRUE(note.check(3, 2));
    EXPECT_EQ(note.unchanged(), 3u);
}

} // namespace
