/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "../key_queue.hpp"
#include <gtest/gtest.h>

namespace {
using pc_ps2::KeyQueue;
using prot::input::Modifiers;

TEST(KeyQueueTest, DropsTheNewestAndTellsTheFirstLossApart) {
    auto queue = KeyQueue{};
    EXPECT_TRUE(queue.is_empty());
    for (auto i = usize{0}; i < prot::input::MAX_EVENTS; ++i) {
        EXPECT_EQ(queue.push({.key = 'a', .modifiers = Modifiers::None}), KeyQueue::Push::Kept);
    }
    EXPECT_EQ(queue.push({.key = 'x', .modifiers = Modifiers::None}), KeyQueue::Push::FirstLost);
    EXPECT_EQ(queue.push({.key = 'y', .modifiers = Modifiers::None}), KeyQueue::Push::Lost);
    EXPECT_EQ(queue.keys().size(), prot::input::MAX_EVENTS);
    EXPECT_EQ(queue.keys().back().key, 'a');
    EXPECT_TRUE(queue.lost());

    queue.clear();
    EXPECT_TRUE(queue.is_empty());
    EXPECT_FALSE(queue.lost());
}
} // namespace
