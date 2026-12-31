/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <string>
#include <string_view>
#include <vector>

#include "../order.hpp"
#include <gtest/gtest.h>

namespace {
using sort::Order;
using Rules = Order::Rules;
using Texts = std::vector<std::string_view>;

/// Two lines, one after the other in a text, and the order |rules| make of them.
class Pair {
  public:
    Pair(std::string_view const lhs, std::string_view const rhs, Rules const rules)
        : m_text(std::string{lhs} + "\n" + std::string{rhs})
        , m_order(m_text, rules)
        , m_lhs(m_order.line_at(0, lhs.size()))
        , m_rhs(m_order.line_at(lhs.size() + 1, rhs.size())) {
        EXPECT_EQ(m_order.text_of(m_lhs), lhs);
        EXPECT_EQ(m_order.text_of(m_rhs), rhs);
        EXPECT_FALSE(m_order(m_lhs, m_lhs));
        EXPECT_NE(m_order(m_lhs, m_rhs), m_order(m_rhs, m_lhs)) << "neither or both go first";
        EXPECT_EQ(m_order.are_same(m_lhs, m_rhs), m_order.are_same(m_rhs, m_lhs));
    }

    /// Whether the first goes first.
    [[nodiscard]]
    auto is_in_order() const -> bool {
        return m_order(m_lhs, m_rhs);
    }

    [[nodiscard]]
    auto are_same() const -> bool {
        return m_order.are_same(m_lhs, m_rhs);
    }

  private:
    std::string m_text;
    Order m_order;
    sort::Line m_lhs;
    sort::Line m_rhs;
};

/// Every two of |texts|, which are in the order |rules| make and none the same, whichever of them
/// is first in the text, and the other way round when reversed.
auto expect_in_order(Texts const &texts, Rules const rules) -> void {
    auto reversed = rules;
    reversed.reversed = true;
    for (auto low = texts.begin(); low != texts.end(); ++low) {
        for (auto high = low + 1; high != texts.end(); ++high) {
            auto const what = std::string{*low} + " and " + std::string{*high};
            EXPECT_TRUE(Pair(*low, *high, rules).is_in_order()) << what;
            EXPECT_FALSE(Pair(*high, *low, rules).is_in_order()) << what;
            EXPECT_FALSE(Pair(*low, *high, rules).are_same()) << what;
            EXPECT_FALSE(Pair(*low, *high, reversed).is_in_order()) << what;
            EXPECT_TRUE(Pair(*high, *low, reversed).is_in_order()) << what;
        }
    }
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without one.
TEST(Order, IsByBytes) {
    expect_in_order({"", std::string_view{"\0", 1}, "\t", " ", "-3", "10", "9", "A", "a", "aa",
                     "ab", "b", "\x7F", "\x80", "\xE4\xB8\xAD", "\xFF"},
                    {});
}

TEST(Order, GoesOnPastTheKey) {
    expect_in_order({"abcdefg", std::string_view{"abcdefg\0", 8},
                     std::string_view{"abcdefg\0\0", 9}, "abcdefgh", "abcdefgh1", "abcdefgh12",
                     "abcdefgh2", "abcdefgi"},
                    {});
}

TEST(Order, IsByNumber) {
    expect_in_order({"-9223372036854775809",
                     "-9223372036854775808",
                     "-100",
                     "-9.5",
                     "-9",
                     "-1.25",
                     "-1.2",
                     "-.5",
                     "0",
                     "0.05",
                     ".5",
                     "0.75",
                     "1",
                     "1.000001",
                     "2",
                     "9",
                     "10",
                     "10.5",
                     "999999999999999999",
                     "1000000000000000000",
                     "18446744073709551615",
                     "18446744073709551616",
                     "100000000000000000000000000000000",
                     "100000000000000000000000000000001"},
                    {.by_number = true});
}

TEST(Order, ReadsTheNumberALineStartsWith) {
    // Each two are the same number written otherwise.
    for (auto const &[lhs, rhs]:
         std::vector<std::pair<std::string_view, std::string_view>>{{"7", "007"},
                                                                    {"7", " \t7"},
                                                                    {"7", "7 apples"},
                                                                    {"7", "7.000"},
                                                                    {"7", "7."},
                                                                    {"7", "7e3"},
                                                                    {"0.5", ".50x"},
                                                                    {"0", ""},
                                                                    {"0", "x"},
                                                                    {"0", "-0"},
                                                                    {"0", "-0.00"},
                                                                    {"0", "+7"},
                                                                    {"0", "--7"},
                                                                    {"0", "- 7"},
                                                                    {"0", "."},
                                                                    {"-7", " -07.0"},
                                                                    {"0", "x7"},
                                                                    {"1", "1,000"}}) {
        EXPECT_TRUE(Pair(lhs, rhs, {.by_number = true, .unique = true}).are_same()) << rhs;
        EXPECT_TRUE(Pair(lhs, rhs, {.by_number = true, .unique = true}).is_in_order()) << rhs;
        EXPECT_TRUE(Pair(rhs, lhs, {.by_number = true, .unique = true}).is_in_order()) << rhs;
    }
}

TEST(Order, TellsTheSameNumberApartByBytes) {
    expect_in_order({"", "+7", "-0", "0", "a", "abc", "b"}, {.by_number = true});
    expect_in_order({" 7", "007", "7", "7 apples", "7.0"}, {.by_number = true});
}

TEST(Order, PutsLinesThatAreAlikeWhereTheyWere) {
    for (auto const reversed: {false, true}) {
        for (auto const by_number: {false, true}) {
            auto const pair = Pair("a line of a text", "a line of a text",
                                   {.by_number = by_number, .reversed = reversed});
            EXPECT_TRUE(pair.is_in_order());
            EXPECT_TRUE(pair.are_same());
        }
    }
    // The first of them is the one kept, also when reversed.
    EXPECT_TRUE(
        Pair("7b", "7a", {.by_number = true, .reversed = true, .unique = true}).is_in_order());
    EXPECT_TRUE(
        Pair("7a", "7b", {.by_number = true, .reversed = true, .unique = true}).is_in_order());
}
// NOLINTEND(modernize-use-trailing-return-type)
} // namespace
