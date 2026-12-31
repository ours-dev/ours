/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "../../common/test/host_threads.hpp"
#include "../sorted_lines.hpp"
#include <gtest/gtest.h>

namespace {
using sort::Order;
using sort::SortedLines;
using Rules = Order::Rules;

struct Sorted {
    std::vector<std::string> lines;
    usize num_found;
    usize threads;
};

auto sorted(std::string_view const text, Rules const rules = {}, usize const threads = 1)
    -> Sorted {
    fake::threads() = {};
    auto const order = Order{text, rules};
    auto const made = SortedLines::create(text, order, threads, ours::Uandle::Invalid).unwrap();
    auto result = Sorted{.lines = {}, .num_found = made.num_found(), .threads = made.threads()};
    for (auto const &line: made.lines()) {
        result.lines.emplace_back(order.text_of(line));
    }
    return result;
}

/// |count| lines of all lengths, some of them the same, that only |seed| decides.
auto lines_of(usize const count, u64 const seed) -> std::vector<std::string> {
    auto lines = std::vector<std::string>{};
    auto state = seed;
    auto const next = [&state] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state >> 20;
    };
    for (auto number = usize{0}; number < count; ++number) {
        auto line = std::to_string(next() % 5000);
        line.append(next() % 40, static_cast<char>('a' + next() % 3));
        lines.push_back(line);
    }
    return lines;
}

auto joined(std::vector<std::string> const &lines) -> std::string {
    auto text = std::string{};
    for (auto const &line: lines) {
        text += line + "\n";
    }
    return text;
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(SortedLines, FindsEveryLine) {
    using Lines = std::vector<std::string>;
    EXPECT_EQ(sorted("").lines, Lines{});
    EXPECT_EQ(sorted("\n").lines, Lines{""});
    EXPECT_EQ(sorted("a").lines, Lines{"a"});
    EXPECT_EQ(sorted("a\n").lines, Lines{"a"});
    EXPECT_EQ(sorted("b\n\na").lines, (Lines{"", "a", "b"}));
    EXPECT_EQ(sorted("\n\n\n").lines, (Lines{"", "", ""}));
    EXPECT_EQ(sorted("c\nb\na\n").num_found, 3U);
}

TEST(SortedLines, IsWhatTheLibrarySorts) {
    // One run, and several of which the last is short, in both cases with an odd number of rounds
    // to merge them and an even one.
    for (auto const count: {2UZ, 1000UZ, 1500UZ, 3000UZ, 5000UZ, 50'000UZ, 100'000UZ}) {
        auto want = lines_of(count, count);
        auto const text = joined(want);
        std::ranges::sort(want);
        for (auto const threads: {1UZ, 3UZ, 16UZ}) {
            auto const made = sorted(text, {}, threads);
            EXPECT_TRUE(made.lines == want) << count << " lines, threads: " << threads;
            EXPECT_EQ(made.num_found, count);
        }
        std::ranges::reverse(want);
        EXPECT_TRUE(sorted(text, {.reversed = true}, 4).lines == want) << count;
    }
}

TEST(SortedLines, KeepsTheFirstOfLinesThatAreTheSame) {
    auto const given = lines_of(60'000, 7);
    auto const text = joined(given);
    for (auto const reversed: {false, true}) {
        auto want = given;
        std::ranges::stable_sort(want, [&](std::string const &lhs, std::string const &rhs) {
            return reversed ? std::stoi(rhs) < std::stoi(lhs) : std::stoi(lhs) < std::stoi(rhs);
        });
        auto const again =
            std::ranges::unique(want, [](std::string const &lhs, std::string const &rhs) {
                return std::stoi(lhs) == std::stoi(rhs);
            });
        want.erase(again.begin(), again.end());
        for (auto const threads: {1UZ, 4UZ}) {
            auto const made =
                sorted(text, {.by_number = true, .reversed = reversed, .unique = true}, threads);
            EXPECT_TRUE(made.lines == want);
            EXPECT_EQ(made.num_found, given.size());
        }
    }
    EXPECT_EQ(sorted("b\na\nb\nb\na\n", {.unique = true}).lines,
              (std::vector<std::string>{"a", "b"}));
}

TEST(SortedLines, TakesALineLongerThanAPieceOfTheText) {
    auto const lines = std::vector<std::string>{"b", std::string(300'000, 'a'), "",
                                                "c", std::string(200'000, 'd'), "a"};
    auto want = lines;
    std::ranges::sort(want);
    for (auto const threads: {1UZ, 4UZ}) {
        auto const made = sorted(joined(lines), {}, threads);
        EXPECT_TRUE(made.lines == want);
        EXPECT_EQ(made.threads, threads) << "finding the lines is work for all, sorting six is not";
    }
}

TEST(SortedLines, TakesATextOfAnySize) {
    // The most pieces of the least size there are, and a byte more, which makes each larger.
    constexpr auto MOST = 64 * (usize{64} << 10);
    for (auto const size: {MOST - 1, MOST, MOST + 1}) {
        auto text = std::string(size, 'b');
        for (auto at = usize{999}; at < size; at += 1000) {
            text[at] = '\n';
        }
        text.back() = 'a';
        auto const made = sorted(text, {}, 16);
        EXPECT_EQ(made.num_found, size / 1000 + 1);
        EXPECT_EQ(made.lines.back(), std::string(999, 'b'));
        EXPECT_EQ(made.lines.front(), text.substr(size - size % 1000));
    }
}

TEST(SortedLines, TakesAThreadForSomeThousandLines) {
    EXPECT_EQ(sorted(joined(lines_of(100, 1)), {}, 16).threads, 1U);
    EXPECT_EQ(sorted(joined(lines_of(3000, 1)), {}, 16).threads, 3U);
    EXPECT_EQ(sorted(joined(lines_of(100'000, 1)), {}, 16).threads, 16U);
    EXPECT_EQ(sorted(joined(lines_of(100'000, 1)), {}, 1).threads, 1U);
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
