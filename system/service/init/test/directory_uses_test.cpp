/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// init::DirectoryUses, the pool of directory uses the components share, on the host: how many it
/// gives out, and that it refuses the one past its limit and goes on refusing.
#include <gtest/gtest.h>
#include <init/directory_uses.hpp>

namespace {
using init::DirectoryUses;
using ours::Status;

TEST(DirectoryUses, GivesOutAsManyAsItsLimit) {
    DirectoryUses uses(3);
    EXPECT_EQ(uses.limit(), 3u);
    EXPECT_EQ(uses.taken(), 0u);
    for (auto count = usize{1}; count <= 3; ++count) {
        EXPECT_EQ(uses.take(), Status::Ok);
        EXPECT_EQ(uses.taken(), count);
    }
}

TEST(DirectoryUses, RefusesThePastItsLimitAndKeepsRefusing) {
    DirectoryUses uses(2);
    ASSERT_EQ(uses.take(), Status::Ok);
    ASSERT_EQ(uses.take(), Status::Ok);
    for (auto round = 0; round < 3; ++round) {
        EXPECT_EQ(uses.take(), Status::NoResource);
        // A refusal gives nothing out, so what was taken stays what the handles were charged for.
        EXPECT_EQ(uses.taken(), 2u);
    }
}

TEST(DirectoryUses, ALimitOfZeroGivesNothing) {
    DirectoryUses uses(0);
    EXPECT_EQ(uses.take(), Status::NoResource);
    EXPECT_EQ(uses.taken(), 0u);
}

TEST(DirectoryUses, IsUsableInAConstantExpression) {
    // The root's own limit is a constant of the build, so the pool must be built from one.
    static constexpr auto POOL = DirectoryUses(5);
    static_assert(POOL.limit() == 5);
    static_assert(POOL.taken() == 0);
}
} // namespace
