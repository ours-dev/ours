/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <random>
#include <span>
#include <string>
#include <vector>

#include "../scanner.hpp"
#include <gtest/gtest.h>

namespace {
using grep::Pattern;
using grep::Scanner;
using Lines = std::vector<std::string>;

/// The lines of |text| that hold |pattern|, each as its number, a ':' and its text, with "..." when
/// that is not all of it. The text is handed over |step| bytes at a time.
auto scan(std::string_view const text, Pattern const &pattern, usize const step) -> Lines {
    auto scanner = Scanner{pattern};
    auto lines = Lines{};
    for (auto rest = text;;) {
        // A chunk of its own, gone by the next.
        auto const chunk = std::vector<u8>(rest.begin(), rest.substr(0, step).end());
        scanner.feed(chunk);
        for (auto line = scanner.next(); line.is_some(); line = scanner.next()) {
            lines.push_back(std::to_string(line->number) + ":" + std::string{line->text} +
                            (line->is_cut ? "..." : ""));
        }
        if (chunk.empty()) {
            return lines;
        }
        rest.remove_prefix(chunk.size());
    }
}

auto pattern_of(std::string_view const text, bool const ignore_case = false) -> Pattern {
    return *Pattern::make(text, ignore_case);
}

/// scan() with chunks of every size up to one that takes all, which have to agree.
auto scan(std::string_view const text, std::string_view const pattern,
          bool const ignore_case = false) -> Lines {
    auto const lines = scan(text, pattern_of(pattern, ignore_case), text.size() + 1);
    for (auto step = usize{1}; step <= text.size(); ++step) {
        EXPECT_EQ(scan(text, pattern_of(pattern, ignore_case), step), lines) << "by " << step;
    }
    return lines;
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Scanner, GivesEachLineThatHoldsThePatternOnce) {
    EXPECT_EQ(scan("one\ntwo two\nthree\ntwo\n", "two"), (Lines{"2:two two", "4:two"}));
    EXPECT_EQ(scan("one\ntwo\n", "four"), Lines{});
    EXPECT_EQ(scan("one\n", "one"), Lines{"1:one"});
}

TEST(Scanner, CountsEmptyLines) {
    EXPECT_EQ(scan("\n\nx\n\nx\n", "x"), (Lines{"3:x", "5:x"}));
}

TEST(Scanner, TakesALastLineThatDoesNotEnd) {
    EXPECT_EQ(scan("a\nb", "b"), Lines{"2:b"});
    EXPECT_EQ(scan("b", "b"), Lines{"1:b"});
    EXPECT_EQ(scan("", "b"), Lines{});
}

TEST(Scanner, NeverFindsAPatternAcrossTwoLines) {
    EXPECT_EQ(scan("ab\ncd\n", "bc"), Lines{});
    EXPECT_EQ(scan("a\nab\n", "aab"), Lines{});
    EXPECT_EQ(scan("a\nb\n", "a\nb"), Lines{});
}

TEST(Scanner, FindsAPatternThatStartsInsideAFailedOne) {
    EXPECT_EQ(scan("aaab\n", "aab"), Lines{"1:aaab"});
    EXPECT_EQ(scan("abababac\n", "ababac"), Lines{"1:abababac"});
    EXPECT_EQ(scan("aabaabaaab\n", "aabaaab"), Lines{"1:aabaabaaab"});
}

TEST(Scanner, IgnoresTheCaseOfLettersAndOfNothingElse) {
    EXPECT_EQ(scan("One\nONE\nnone\nbone1\n", "oNe", true),
              (Lines{"1:One", "2:ONE", "3:none", "4:bone1"}));
    EXPECT_EQ(scan("One\none\n", "one"), Lines{"2:one"});
    // Each is the other's bit 5, as 'A' is 'a''s.
    EXPECT_EQ(scan("@\n`\n[\n{\n", "`", true), Lines{"2:`"});
    EXPECT_EQ(scan("@\n`\n[\n{\n", "[", true), Lines{"3:["});
}

TEST(Scanner, TakesBytesThatAreNoText) {
    using namespace std::string_view_literals;
    EXPECT_EQ(scan("\0\xFF\n\x80x\0y\n"sv, "x\0y"sv), Lines{std::string{"2:\x80x\0y"sv}});
}

TEST(Scanner, FindsInALineOfAnyLengthAndShowsItsStart) {
    auto const long_line = std::string(Scanner::MAX_SHOWN, 'a');
    EXPECT_EQ(scan(long_line + "\n", "aaa"), Lines{"1:" + long_line});
    EXPECT_EQ(scan(long_line + "xyz\nxyz\n", "xyz"), (Lines{"1:" + long_line + "...", "2:xyz"}));
}

TEST(Scanner, AgreesWithSearchingEachLine) {
    // Few letters, so that patterns nearly fit over and over.
    auto random = std::mt19937{20261230};
    auto const text_of = [&random](usize const size, std::string_view const letters) {
        auto text = std::string(size, ' ');
        std::ranges::generate(text, [&] { return letters[random() % letters.size()]; });
        return text;
    };
    for (auto round = 0; round < 2000; ++round) {
        auto const text = text_of(random() % 60, "aaabb\n");
        auto const pattern = text_of(1 + random() % 6, "aab");
        auto expected = Lines{};
        auto number = 0;
        for (auto rest = std::string_view{text}; !rest.empty();) {
            auto const line = rest.substr(0, rest.find('\n'));
            number += 1;
            if (line.contains(pattern)) {
                expected.push_back(std::to_string(number) + ":" + std::string{line});
            }
            rest.remove_prefix(std::min(line.size() + 1, rest.size()));
        }
        EXPECT_EQ(scan(text, pattern_of(pattern), 1 + random() % 9), expected)
            << '"' << pattern << "\" in \"" << text << '"';
    }
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
