/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Host-side tests for the order init hooks run in: by level, every one exactly once, and none
// before the boot says that the level after its own is next.
#include <gktl/init_hook.hpp>

#include <array>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {
using gktl::InitHook;
using gktl::InitLevel;
using gktl::InitSequence;

std::string RAN;

template <char NAME>
auto run() -> void {
    RAN.push_back(NAME);
}

// NOLINTBEGIN(modernize-use-trailing-return-type): gtest's macro writes the signature.
TEST(InitSequence, RunsByLevelWhateverOrderTheLinkerLeft) {
    RAN.clear();
    static constexpr auto HOOKS = std::array{
        InitHook{.fn = run<'d'>, .level = InitLevel::Irq, .name = "d"},
        InitHook{.fn = run<'a'>, .level = InitLevel::Acpi, .name = "a"},
        InitHook{.fn = run<'c'>, .level = InitLevel::Heap, .name = "c"},
        InitHook{.fn = run<'b'>, .level = InitLevel::CpuTopology, .name = "b"},
    };
    auto table = std::array{HOOKS.data(), &HOOKS[1], &HOOKS[2], &HOOKS[3]};
    auto sequence = InitSequence{table};

    sequence.advance_to(InitLevel::Complete);
    EXPECT_EQ(RAN, "abcd");
    EXPECT_EQ(sequence.num_waiting(), 0U);
}

TEST(InitSequence, HoldsBackTheLevelItIsToldOf) {
    RAN.clear();
    static constexpr auto HOOKS = std::array{
        InitHook{.fn = run<'h'>, .level = InitLevel::Heap, .name = "h"},
        InitHook{.fn = run<'v'>, .level = InitLevel::Vmm, .name = "v"},
    };
    auto table = std::array{HOOKS.data(), &HOOKS[1]};
    auto sequence = InitSequence{table};

    sequence.advance_to(InitLevel::Heap);
    EXPECT_EQ(RAN, "");
    sequence.advance_to(InitLevel::Vmm);
    EXPECT_EQ(RAN, "h");
    sequence.advance_to(InitLevel::Vmm);
    EXPECT_EQ(RAN, "h") << "a level that is announced twice runs nothing twice";
    sequence.advance_to(InitLevel::Irq);
    EXPECT_EQ(RAN, "hv");
}

TEST(InitSequence, KeepsTheLinkersOrderWithinALevel) {
    RAN.clear();
    static constexpr auto HOOKS = std::array{
        InitHook{.fn = run<'1'>, .level = InitLevel::Vmm, .name = "1"},
        InitHook{.fn = run<'2'>, .level = InitLevel::Vmm, .name = "2"},
        InitHook{.fn = run<'3'>, .level = InitLevel::Vmm, .name = "3"},
        InitHook{.fn = run<'0'>, .level = InitLevel::Pmm, .name = "0"},
    };
    auto table = std::array{&HOOKS[2], &HOOKS[3], HOOKS.data(), &HOOKS[1]};
    auto sequence = InitSequence{table};

    sequence.advance_to(InitLevel::Complete);
    EXPECT_EQ(RAN, "0123");
}

TEST(InitSequence, AnEmptyTableRunsNothing) {
    auto sequence = InitSequence{{}};
    sequence.advance_to(InitLevel::Complete);
    EXPECT_EQ(sequence.num_waiting(), 0U);
}

TEST(InitSequence, HookAtCompleteNeverRuns) {
    RAN.clear();
    static constexpr auto HOOKS = std::array{
        InitHook{.fn = run<'p'>, .level = InitLevel::Platform, .name = "p"},
        InitHook{.fn = run<'c'>, .level = InitLevel::Complete, .name = "c"},
    };
    auto table = std::array{HOOKS.data(), &HOOKS[1]};
    auto sequence = InitSequence{table};

    sequence.advance_to(InitLevel::Complete);
    EXPECT_EQ(RAN, "p");
    EXPECT_EQ(sequence.num_waiting(), 1U);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
