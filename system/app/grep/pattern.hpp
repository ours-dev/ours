/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef GREP_PATTERN_HPP
#define GREP_PATTERN_HPP 1

#include <ours/types.hpp>

#include <array>
#include <string_view>

#include <ustl/option.hpp>

namespace grep {
/// The characters to look for, taken as they are: none of them stands for others.
///
/// It is searched for by Knuth, Morris and Pratt's method. All that has to be known of the bytes
/// gone by is how many of the pattern's first characters they end in, a number the caller keeps, so
/// a line can come in pieces of any size and no byte is looked at twice.
class Pattern final {
  public:
    static constexpr auto MAX_SIZE = usize{255};

    /// |text| as a pattern, in which an ASCII letter also finds its other case if |ignore_case|.
    ///
    /// Returns:
    ///   - NONE: |text| is empty or longer than MAX_SIZE.
    [[nodiscard]]
    static auto make(std::string_view text, bool ignore_case) -> ustl::Option<Pattern>;

    /// How far the pattern has been found after |piece|, when it was |found| before it: 0 where a
    /// line begins.
    ///
    /// Post:
    ///   - Once the whole pattern has been found, that is still so after any piece.
    [[nodiscard]]
    auto advance(usize found, std::string_view piece) const -> usize;

    /// Whether |found| says that the whole pattern has been found.
    [[nodiscard]]
    auto is_whole(usize const found) const -> bool {
        return found == m_size;
    }

  private:
    Pattern() = default;

    /// |character| as it is compared.
    [[nodiscard]]
    auto fold(char character) const -> char;

    std::array<char, MAX_SIZE> m_text{};
    /// For each count of characters found, less one: how many are still found when the next one
    /// does not fit, the most of its first characters that those also end in.
    std::array<u8, MAX_SIZE> m_shorter{};
    usize m_size = 0;
    bool m_ignore_case = false;
};
} // namespace grep

#endif // #ifndef GREP_PATTERN_HPP
