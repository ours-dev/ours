/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <string>

#include <gtest/gtest.h>
#include <kshell/command_words.hpp>

namespace {
/// A command name followed by |arguments| arguments.
auto line_with(usize const arguments) -> std::string {
    auto line = std::string("name");
    for (usize i = 0; i < arguments; ++i) {
        line += " a";
    }
    return line;
}

TEST(CommandWords, CutsALineAtItsSpacesAndTabs) {
    auto line = std::string("  ktest \tsel=all   shuffle ");
    auto words = kshell::CommandWords::split(line.data());
    ASSERT_EQ(words.value().count(), 3U);
    EXPECT_STREQ(words.value().argv()[0], "ktest");
    EXPECT_STREQ(words.value().argv()[1], "sel=all");
    EXPECT_STREQ(words.value().argv()[2], "shuffle");
}

TEST(CommandWords, FindsNoWordOnABlankLine) {
    auto line = std::string(" \t ");
    EXPECT_EQ(kshell::CommandWords::split(line.data()).value().count(), 0U);
}

TEST(CommandWords, TakesAsManyArgumentsAsACommandCan) {
    auto line = line_with(gktl::MAX_OPTIONS) + "  ";
    EXPECT_EQ(kshell::CommandWords::split(line.data()).value().count(), gktl::MAX_OPTIONS + 1);
}

TEST(CommandWords, GivesNoWordsForOneArgumentMore) {
    auto line = line_with(gktl::MAX_OPTIONS + 1);
    EXPECT_TRUE(kshell::CommandWords::split(line.data()).is_none());
}
} // namespace
