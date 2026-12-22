/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_FILE_TEXT_HPP
#define COUNTERS_FILE_TEXT_HPP 1

#include <ours/types.hpp>

#include <ranges>
#include <span>
#include <string_view>

#include <ustl/option.hpp>

/// The text of the files the counters directory serves, written by the service and read by a
/// client, in one place so that the two cannot disagree:
///
///   - a counter's file is its value in decimal and a newline: "15\n";
///   - a group's file is a line for each counter at or below the group, a name relative to the
///     group, one space and the counter's file: "steal_ns 99\nsteals 15\n".
namespace counters {
/// The bytes of a text as the unsigned bytes the io calls read and write, the same memory.
[[nodiscard]]
auto bytes_of(std::span<char> text) -> std::span<u8>;

[[nodiscard]]
auto bytes_of(std::string_view text) -> std::span<u8 const>;

/// The most characters a value is written as: a sign and the 19 digits of the largest magnitude.
inline constexpr auto RENDERED_VALUE_MAX = usize{20};

/// Writes the file of a counter holding |value| into |out|. Returns the text written, a view of
/// the front of |out|; none when there is no room for all of it.
[[nodiscard]]
auto write_counter_file(i64 value, std::span<char> out) -> ustl::Option<std::string_view>;

/// The value a counter's file holds: a decimal and one newline, and nothing more.
[[nodiscard]]
auto parse_counter_file(std::string_view text) -> ustl::Option<i64>;

/// Writes a line of a group's file, "<name> <value>\n", into |out|. Returns the text written, a
/// view of the front of |out|; none when there is no room for all of it.
[[nodiscard]]
auto write_group_line(std::string_view name, i64 value, std::span<char> out)
    -> ustl::Option<std::string_view>;

/// One line of a group's file: a counter, named from the group the file belongs to, and its value.
struct GroupLine {
    std::string_view name;
    i64 value;
};

/// The text of a group's file, checked: every line is "<name> <value>" with the single space
/// between and a newline after, and there is nothing else. What is checked once is then read as
/// a range of lines, which cannot fail.
class GroupText final {
    // Declared first: a function whose return type is deduced is defined before its first use.
    [[nodiscard]]
    static auto pieces(std::string_view const text, usize const count) {
        return text | std::views::split('\n') | std::views::take(count) |
               std::views::transform([](auto const piece) { return std::string_view{piece}; });
    }

  public:
    /// |text| as a group's file, or none for text that is not one: a line with no name or no
    /// value, a value that is no number, a blank line, text left without its newline.
    [[nodiscard]]
    static auto parse(std::string_view text) -> ustl::Option<GroupText>;

    /// How many lines there are.
    [[nodiscard]]
    constexpr auto count() const -> usize {
        return m_count;
    }

    /// The lines, in the file's order. Views into the text parse() was given. The range is
    /// made by the call and read once, where it is made: a split of the text is not read through a
    /// const object.
    [[nodiscard]]
    auto lines() const {
        return pieces(m_text, m_count) |
               std::views::transform([](std::string_view const piece) { return line_of(piece); });
    }

  private:
    constexpr GroupText(std::string_view const text, usize const count)
        : m_text(text), m_count(count) {}

    /// The line a checked piece of the text is.
    [[nodiscard]]
    static auto line_of(std::string_view piece) -> GroupLine;

    std::string_view m_text;
    usize m_count;
};
} // namespace counters

#endif // #ifndef COUNTERS_FILE_TEXT_HPP
