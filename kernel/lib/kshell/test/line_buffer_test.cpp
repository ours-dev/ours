/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <string>
#include <string_view>

#include <gtest/gtest.h>
#include <kshell/line_buffer.hpp>

namespace {
auto type(kshell::LineBuffer &line, std::string_view const text) -> void {
    for (auto const c: text) {
        line.push(c);
    }
}

TEST(LineBuffer, TakesTheLineAsTypedAndStartsOver) {
    kshell::LineBuffer line;
    type(line, "ktest sel=all");
    EXPECT_STREQ(line.take().value(), "ktest sel=all");
    EXPECT_STREQ(line.take().value(), "");
}

TEST(LineBuffer, TakesALineOfExactlyItsCapacity) {
    kshell::LineBuffer line;
    auto const full = std::string(kshell::LineBuffer::CAPACITY, 'a');
    type(line, full);
    EXPECT_STREQ(line.take().value(), full.c_str());
}

TEST(LineBuffer, GivesNoTextForALongerLine) {
    kshell::LineBuffer line;
    type(line, std::string(kshell::LineBuffer::CAPACITY + 10, 'a'));
    EXPECT_EQ(line.typed(), kshell::LineBuffer::CAPACITY + 10);
    EXPECT_TRUE(line.take().is_none());

    type(line, "help");
    EXPECT_STREQ(line.take().value(), "help");
}

TEST(LineBuffer, ErasingTheExcessMakesTheLineWholeAgain) {
    kshell::LineBuffer line;
    type(line, std::string(kshell::LineBuffer::CAPACITY - 1, 'a'));
    type(line, "bcd");
    EXPECT_TRUE(line.pop());
    EXPECT_TRUE(line.pop());

    auto const expected = std::string(kshell::LineBuffer::CAPACITY - 1, 'a') + 'b';
    EXPECT_STREQ(line.take().value(), expected.c_str());
}

TEST(LineBuffer, HasNothingToEraseWhenEmpty) {
    kshell::LineBuffer line;
    EXPECT_FALSE(line.pop());
    type(line, "a");
    EXPECT_TRUE(line.pop());
    EXPECT_FALSE(line.pop());
}
} // namespace
