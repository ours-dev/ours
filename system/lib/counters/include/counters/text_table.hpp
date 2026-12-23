/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_TEXT_TABLE_HPP
#define COUNTERS_TEXT_TABLE_HPP 1

#include <ours/types.hpp>

#include <algorithm>
#include <array>
#include <string_view>

#include <counters/file_text.hpp>
#include <counters/group.hpp>

/// Counters as a table of text, a row a counter: its whole name and, on the right, its value. Each
/// line is handed to |emit| as a view that lasts until |emit| returns.
namespace counters {
namespace priv {
    /// The table of the counters |for_each_row| calls its visitor with, as a name in two parts, the
    /// group and the rest, and a value. It is called twice, once for the widths and once to write,
    /// and must give the same rows both times.
    auto write_rows(std::string_view const group, auto &&for_each_row, auto &&emit) -> void {
        constexpr auto NAME_HEADING = std::string_view{"counter"};
        constexpr auto VALUE_HEADING = std::string_view{"value"};

        auto digits = std::array<char, RENDERED_VALUE_MAX + 1>{};
        auto const value_text = [&](i64 const value) -> std::string_view {
            // A counter's file is its value and a newline; the buffer holds the longest of them.
            auto const file = write_counter_file(value, digits).value();
            return file.substr(0, file.size() - 1);
        };
        // The dot between the group and the rest, when there is a group.
        auto dot = std::string_view{};
        if (!group.empty()) {
            dot = ".";
        }

        // The widths first: a column is as wide as the widest thing in it.
        auto name_width = NAME_HEADING.size();
        auto value_width = VALUE_HEADING.size();
        for_each_row([&](std::string_view const name, i64 const value) {
            name_width = std::max(name_width, group.size() + dot.size() + name.size());
            value_width = std::max(value_width, value_text(value).size());
        });

        // Room for the borders, the longest name and the longest value.
        auto line = std::array<char, MAX_NAME_BYTES + RENDERED_VALUE_MAX + 8>{};
        auto size = usize{0};
        auto const add = [&](std::string_view const piece) {
            size += piece.copy(line.data() + size, line.size() - size);
        };
        auto const fill = [&](char const with, usize const count) {
            for (auto index = usize{0}; index < count && size < line.size(); ++index) {
                line[size++] = with;
            }
        };
        auto const end_line = [&] {
            emit(std::string_view{line.data(), size});
            size = 0;
        };
        auto const rule = [&] {
            add("+");
            fill('-', name_width + 2);
            add("+");
            fill('-', value_width + 2);
            add("+");
            end_line();
        };
        auto const cells = [&](std::string_view const head, std::string_view const between,
                               std::string_view const name, std::string_view const value) {
            add("| ");
            add(head);
            add(between);
            add(name);
            fill(' ', name_width - head.size() - between.size() - name.size());
            add(" | ");
            fill(' ', value_width - value.size());
            add(value);
            add(" |");
            end_line();
        };

        rule();
        cells("", "", NAME_HEADING, VALUE_HEADING);
        rule();
        for_each_row([&](std::string_view const name, i64 const value) {
            cells(group, dot, name, value_text(value));
        });
        rule();
    }
} // namespace priv

/// The table of the group |group| ("" for every counter), whose file is |text|.
auto write_table(std::string_view const group, GroupText const &text, auto &&emit) -> void {
    priv::write_rows(
        group,
        [&](auto &&visit) {
            for (auto const line: text.lines()) {
                visit(line.name, line.value);
            }
        },
        emit);
}

/// The table of the one counter |name|.
auto write_counter_table(std::string_view const name, i64 const value, auto &&emit) -> void {
    priv::write_rows("", [&](auto &&visit) { visit(name, value); }, emit);
}
} // namespace counters

#endif // #ifndef COUNTERS_TEXT_TABLE_HPP
