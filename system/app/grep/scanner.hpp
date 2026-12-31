/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef GREP_SCANNER_HPP
#define GREP_SCANNER_HPP 1

#include <ours/types.hpp>

#include <array>
#include <span>
#include <string_view>

#include "pattern.hpp"
#include <ustl/option.hpp>

namespace grep {
/// Finds the lines of one file that hold a pattern, from the file's bytes in chunks of any size:
///
///     auto scanner = Scanner{pattern};
///     do {
///         ... read a chunk, an empty one at the end of the file ...
///         scanner.feed(chunk);
///         for (auto line = scanner.next(); line.is_some(); line = scanner.next()) { ... }
///     } while (!chunk.empty());
///
/// A line ends with '\n' or with the file, and can be longer than any chunk: it is searched whole,
/// and MAX_SHOWN bytes of it are kept to show.
class Scanner final {
  public:
    static constexpr auto MAX_SHOWN = usize{1024};

    struct Line {
        /// From 1.
        u64 number;

        /// The line without its '\n', or its first MAX_SHOWN bytes. Valid until the next call.
        std::string_view text;

        /// Whether the line goes on after |text|.
        bool is_cut;
    };

    /// |pattern| outlives the scanner.
    explicit Scanner(Pattern const &pattern) : m_pattern(pattern) {}

    /// Takes the file's next bytes, or none when it has ended.
    ///
    /// Pre:
    ///   - next() has answered NONE for the chunk before, which was not empty.
    ///   - |chunk| stays as it is until next() answers NONE.
    auto feed(std::span<u8 const> chunk) -> void;

    /// The next line that holds the pattern.
    ///
    /// Returns:
    ///   - NONE: the chunk holds the end of no other such line.
    [[nodiscard]]
    auto next() -> ustl::Option<Line>;

  private:
    /// Ends the line that |piece| is the last of, and returns it if it holds the pattern.
    [[nodiscard]]
    auto end_line(std::string_view piece) -> ustl::Option<Line>;

    /// Puts |piece|, which the line goes on after, by for when it ends.
    auto keep(std::string_view piece) -> void;

    Pattern const &m_pattern;
    /// What of the chunk has not been looked at.
    std::string_view m_rest{};
    bool m_has_ended = false;

    u64 m_lines_before = 0;
    /// Of the line that is being read: how far the pattern has been found in it, and how many of
    /// its bytes were in chunks gone by. The first MAX_SHOWN of those are in m_kept.
    usize m_found = 0;
    u64 m_size_before = 0;
    std::array<char, MAX_SHOWN> m_kept{};
};
} // namespace grep

#endif // #ifndef GREP_SCANNER_HPP
