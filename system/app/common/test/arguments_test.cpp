/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <array>
#include <string_view>

#include <app/arguments.hpp>
#include <gtest/gtest.h>

namespace {
using app::Arguments;
using namespace std::string_view_literals;

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Arguments, AreTakenInOrder) {
    auto const args = std::array{"/a"sv, ""sv, "-x"sv};
    auto arguments = Arguments{args};
    EXPECT_EQ(*arguments.next(), "/a");
    EXPECT_EQ(*arguments.next(), "");
    EXPECT_EQ(*arguments.next(), "-x");
    EXPECT_TRUE(arguments.next().is_none());
    EXPECT_TRUE(arguments.next().is_none());
}

TEST(Arguments, GiveAnOptionWhatIsAttachedOrTheNextOfThem) {
    auto const args = std::array{"4"sv, "5"sv};
    auto arguments = Arguments{args};
    EXPECT_EQ(*arguments.value("64K"), "64K");
    EXPECT_EQ(*arguments.number("3", 16), 3U);
    EXPECT_EQ(*arguments.value(""), "4");
    EXPECT_EQ(*arguments.number("", 16), 5U);
    EXPECT_TRUE(arguments.value("").is_none());
    EXPECT_TRUE(arguments.number("", 16).is_none());
}

TEST(Arguments, HoldNumbersFromOneToTheMost) {
    auto arguments = Arguments{{}};
    EXPECT_EQ(*arguments.number("1", 1), 1U);
    EXPECT_EQ(*arguments.number("16", 16), 16U);
    for (auto const text: {"0"sv, "17"sv, "4K"sv, "-1"sv, "18446744073709551616"sv}) {
        EXPECT_TRUE(arguments.number(text, 16).is_none()) << text;
    }
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
