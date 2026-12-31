/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SORT_ORDER_HPP
#define SORT_ORDER_HPP 1

#include <ours/types.hpp>

#include <compare>
#include <string_view>

namespace sort {
/// A line of a text, by where it is in that, its '\n' left out.
struct Line {
    /// What Order::line_at() makes of its first bytes, so that most lines are told apart without a
    /// look at the text, which is anywhere in memory.
    u64 key;

    u32 offset;
    u32 size;
};

/// Which of two lines of a text goes first.
///
/// It tells any two lines apart, the ones that are alike by where they are. So there is one way to
/// sort a text, and neither the algorithm nor the number of threads shows in the result.
class Order final {
  public:
    /// The most bytes a text may have, for Line to say where a line is.
    static constexpr auto MAX_TEXT = ~u32{0};

    /// Without any, lines go by their bytes, the lowest first.
    struct Rules {
        /// By the number a line starts with, and by their bytes only when that is the same.
        ///
        /// A number is blanks, a '-', digits, a '.' and digits, each of which may be missing. A
        /// line that starts with none counts as 0. There is no limit to the digits.
        bool by_number = false;

        /// The other way round.
        bool reversed = false;

        /// Of lines that are the same, by their number or by their bytes, the first one counts.
        bool unique = false;
    };

    /// The order |rules| make of the lines of |text|, which outlives this object.
    ///
    /// Pre:
    ///   - |text| has at most MAX_TEXT bytes.
    Order(std::string_view const text, Rules const rules) : m_text(text), m_rules(rules) {}

    /// The line of |size| bytes at |offset|.
    [[nodiscard]]
    auto line_at(usize offset, usize size) const -> Line;

    [[nodiscard]]
    auto text_of(Line const &line) const -> std::string_view {
        return m_text.substr(line.offset, line.size);
    }

    /// Whether |lhs| goes before |rhs|.
    [[nodiscard]]
    auto operator()(Line const &lhs, Line const &rhs) const -> bool;

    /// Whether |lhs| and |rhs| are the same to Rules::unique.
    [[nodiscard]]
    auto are_same(Line const &lhs, Line const &rhs) const -> bool;

    [[nodiscard]]
    auto rules() const -> Rules const & {
        return m_rules;
    }

  private:
    /// Compares two lines by the rules alone.
    [[nodiscard]]
    auto compare(Line const &lhs, Line const &rhs) const -> std::strong_ordering;

    std::string_view m_text;
    Rules m_rules;
};
} // namespace sort

#endif // #ifndef SORT_ORDER_HPP
