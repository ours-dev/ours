/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <charconv>
#include <limits>

#include "appender.hpp"
#include <counters/file_text.hpp>

namespace counters {
namespace {
    /// A number read from the front of a text, and what follows it.
    struct Number {
        i64 value;
        std::string_view rest;
    };

    /// The decimal at the front of |text|: an optional '-' and at least one digit. from_chars reads
    /// no sign but '-' and no space, and says out of range for what an i64 cannot hold.
    auto parse_number(std::string_view const text) -> ustl::Option<Number> {
        auto value = i64{0};
        auto const end = text.data() + text.size();
        auto const [stopped, error] = std::from_chars(text.data(), end, value);
        if (error != std::errc{}) {
            return ustl::none();
        }
        return ustl::some(Number{.value = value, .rest = {stopped, end}});
    }

    /// The name and the value of one line of a group's file, without its newline.
    auto split_line(std::string_view const line) -> ustl::Option<GroupLine> {
        auto const space = line.find(' ');
        if (space == std::string_view::npos || space == 0) {
            return ustl::none();
        }
        auto const number = parse_number(line.substr(space + 1));
        if (number.is_none() || !number->rest.empty()) {
            return ustl::none();
        }
        return ustl::some(GroupLine{.name = line.substr(0, space), .value = number->value});
    }
} // namespace

auto bytes_of(std::span<char> const text) -> std::span<u8> {
    return {reinterpret_cast<u8 *>(text.data()), text.size()};
}

auto bytes_of(std::string_view const text) -> std::span<u8 const> {
    return {reinterpret_cast<u8 const *>(text.data()), text.size()};
}

auto write_counter_file(i64 const value, std::span<char> const out)
    -> ustl::Option<std::string_view> {
    // A sign and the digits of the largest magnitude are all RENDERED_VALUE_MAX holds.
    static_assert(RENDERED_VALUE_MAX >= std::numeric_limits<i64>::digits10 + 2);
    auto const end = out.data() + out.size();
    auto const [stopped, error] = std::to_chars(out.data(), end, value);
    if (error != std::errc{} || stopped == end) {
        return ustl::none();
    }
    *stopped = '\n';
    return ustl::some(std::string_view{out.data(), static_cast<usize>(stopped - out.data()) + 1});
}

auto parse_counter_file(std::string_view const text) -> ustl::Option<i64> {
    auto const number = parse_number(text);
    if (number.is_none() || number->rest != "\n") {
        return ustl::none();
    }
    return ustl::some(number->value);
}

auto write_group_line(std::string_view const name, i64 const value, std::span<char> const out)
    -> ustl::Option<std::string_view> {
    // The name, a space, and then what a counter's file says.
    Appender line(out);
    line.add(name).add(" ");
    if (!line.fits()) {
        return ustl::none();
    }
    auto const number = write_counter_file(value, out.subspan(line.size()));
    if (number.is_none()) {
        return ustl::none();
    }
    return ustl::some(std::string_view{out.data(), line.size() + number->size()});
}

auto GroupText::parse(std::string_view const text) -> ustl::Option<GroupText> {
    if (!text.empty() && !text.ends_with('\n')) {
        return ustl::none();
    }
    auto const count = static_cast<usize>(std::ranges::count(text, '\n'));
    // Each piece up to the last newline is a line, and a blank one is none.
    if (!std::ranges::all_of(pieces(text, count), [](std::string_view const piece) {
            return split_line(piece).is_some();
        })) {
        return ustl::none();
    }
    return ustl::some(GroupText{text, count});
}

auto GroupText::line_of(std::string_view const piece) -> GroupLine {
    // Checked by parse(), so it splits.
    return *split_line(piece);
}
} // namespace counters
