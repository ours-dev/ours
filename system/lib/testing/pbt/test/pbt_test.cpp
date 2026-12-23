/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <string>
#include <vector>

#include <cstdlib>

#include <gtest/gtest.h>
#include <pbt/pbt.hpp>

namespace {
struct StackOp final {
    enum class Kind : u8 {
        Push,
        Pop,
    };

    Kind kind;
    u32 value;
};

auto format_op(StackOp const &op) -> std::string {
    if (op.kind == StackOp::Kind::Push) {
        return "Push(" + std::to_string(op.value) + ")";
    }
    return "Pop()";
}

TEST(PbtRng, DeterministicForSameSeed) {
    auto a = pbt::Rng(0x12345678ULL);
    auto b = pbt::Rng(0x12345678ULL);
    for (auto i = usize{0}; i < 64; ++i) {
        EXPECT_EQ(a.next_u64(), b.next_u64());
    }
}

TEST(PbtRng, RangeStaysWithinInclusiveBounds) {
    auto rng = pbt::Rng(0xdeadbeefULL);
    for (auto i = usize{0}; i < 1000; ++i) {
        auto const v = rng.range(10, 20);
        EXPECT_GE(v, 10u);
        EXPECT_LE(v, 20u);
    }
    EXPECT_EQ(rng.range(7, 7), 7u);
}

TEST(PbtForAll, PassesValidPropertyAndReportsFailingProperty) {
    auto const config = pbt::Config{
        .seed = 42, .iterations = 50, .max_shrink_steps = pbt::DEFAULT_MAX_SHRINK_STEPS};
    auto const ok = pbt::for_all(
        "addition_commutes", config,
        [](pbt::Rng &rng) { return std::pair{rng.range(0, 1000), rng.range(0, 1000)}; },
        [](std::pair<u64, u64> const &p) {
            if (p.first + p.second != p.second + p.first) {
                return pbt::Outcome::fail("not commutative");
            }
            return pbt::Outcome::pass();
        },
        [](std::pair<u64, u64> const &p) {
            return std::to_string(p.first) + "," + std::to_string(p.second);
        });
    EXPECT_TRUE(ok.passed);

    auto const fail = pbt::for_all(
        "always_below_ten", config, [](pbt::Rng &rng) { return rng.range(0, 100); },
        [](u64 const value) {
            if (value >= 10) {
                return pbt::Outcome::fail("value >= 10");
            }
            return pbt::Outcome::pass();
        },
        [](u64 const value) { return std::to_string(value); });
    EXPECT_FALSE(fail.passed);
    EXPECT_NE(fail.summary().find("OURS_PBT_SEED="), std::string::npos);
}

TEST(PbtStateMachine, ShrinksLongFailingSequenceToMinimalReproducer) {
    // Inject a synthetic bug: the SUT fails whenever Push(7) is followed later
    // by a Pop(), regardless of unrelated operations around or between them.
    auto const config = pbt::Config{.seed = 0x99ULL, .iterations = 10, .max_shrink_steps = 500};
    auto const report = pbt::check_state_machine<StackOp>(
        "SyntheticPush7PopBug", config,
        [](pbt::Rng &rng) {
            std::vector<StackOp> ops;
            ops.reserve(60);
            for (auto i = usize{0}; i < 25; ++i) {
                ops.push_back(StackOp{StackOp::Kind::Push, static_cast<u32>(rng.range(0, 5))});
            }
            ops.push_back(StackOp{StackOp::Kind::Push, 7});
            for (auto i = usize{0}; i < 20; ++i) {
                ops.push_back(StackOp{StackOp::Kind::Push, static_cast<u32>(rng.range(0, 5))});
            }
            ops.push_back(StackOp{StackOp::Kind::Pop, 0});
            for (auto i = usize{0}; i < 10; ++i) {
                ops.push_back(StackOp{StackOp::Kind::Push, static_cast<u32>(rng.range(0, 5))});
            }
            return ops;
        },
        [](std::span<StackOp const> const ops) {
            auto saw_seven = false;
            for (auto const &op: ops) {
                if (op.kind == StackOp::Kind::Push && op.value == 7) {
                    saw_seven = true;
                } else if (op.kind == StackOp::Kind::Pop && saw_seven) {
                    return pbt::Outcome::fail("popped after Push(7)");
                }
            }
            return pbt::Outcome::pass();
        },
        format_op);

    EXPECT_FALSE(report.passed);
    EXPECT_GT(report.original_steps, 50u);
    EXPECT_EQ(report.shrunk_steps, 2u) << report.summary();
    EXPECT_NE(report.trace.find("Push(7)"), std::string::npos);
    EXPECT_NE(report.trace.find("Pop()"), std::string::npos);
}

TEST(PbtConfig, ParsesEnvOverrides) {
    setenv("OURS_PBT_SEED", "0x1234", 1);
    setenv("OURS_PBT_ITERS", "77", 1);
    auto const config = pbt::Config::from_env();
    unsetenv("OURS_PBT_SEED");
    unsetenv("OURS_PBT_ITERS");

    EXPECT_EQ(config.seed, u64{0x1234});
    EXPECT_EQ(config.iterations, 77u);
}

} // namespace
