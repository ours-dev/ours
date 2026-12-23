/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "shell_stats.hpp"

#include <ours/status.hpp>

#include <array>
#include <span>

#include <counters/client.hpp>
#include <counters/group.hpp>
#include <counters/text_table.hpp>
#include <ort/debug.hpp>

namespace shell {
namespace {
    /// The most text of a group this shell shows. It has no allocator, so a larger group is refused
    /// whole (BufferTooSmall) rather than shown in part.
    constexpr auto GROUP_BYTES = usize{16 * 1024};

    /// Room for the completions of one group; a list that does not fit completes nothing.
    constexpr auto COMPLETION_BYTES = usize{4 * 1024};

    auto print_line(std::string_view const line) -> void {
        auto _ = ort::debug_line(line);
    }
} // namespace

auto show_stats(std::string_view name) -> void {
    // A group completed by Tab ends in the dot that lets the next word be typed.
    if (name.ends_with('.')) {
        name.remove_suffix(1);
    }
    static std::array<char, GROUP_BYTES> TEXT;
    auto const client = counters::Client{};

    auto const group = client.read_group(name, TEXT);
    if (group.is_ok()) {
        counters::write_table(name, group.unwrap(), print_line);
        return;
    }
    auto status = group.unwrap_err();
    // Not a group, so perhaps a counter.
    if (status == ours::Status::NotDir) {
        auto const value = client.value(name);
        if (value.is_ok()) {
            counters::write_counter_table(name, value.unwrap(), print_line);
            return;
        }
        status = value.unwrap_err();
    }
    auto _ =
        ort::debug_line({"shell: stats ", name, ": ", std::string_view{ours::to_string(status)}});
}

auto complete_stats(std::string_view const typed) -> Completed {
    static std::array<char, COMPLETION_BYTES> TEXT;
    static std::array<char, counters::MAX_NAME_BYTES> COMMON;

    auto const found = counters::Client{}.complete(typed, TEXT);
    if (found.is_err()) {
        return {.added = {}, .listed = false};
    }
    auto const completions = found.unwrap();
    auto const common = completions.common_prefix();
    if (common.size() > typed.size()) {
        // Copied, since |common| may be a view of the local object.
        auto const added = common.substr(typed.size());
        auto const size = added.copy(COMMON.data(), COMMON.size());
        return {.added = {COMMON.data(), size}, .listed = false};
    }
    if (completions.count() < 2) {
        return {.added = {}, .listed = false};
    }

    // Each name without the group it is listed from, which the line already says.
    auto skip = usize{0};
    if (!completions.group().empty()) {
        skip = completions.group().size() + 1;
    }
    auto _ = ort::debug_write("\n");
    for (auto rest = completions.text(); !rest.empty();) {
        auto const line = rest.substr(0, rest.find('\n'));
        auto _ = ort::debug_write(line.substr(skip));
        auto _ = ort::debug_write(" ");
        rest.remove_prefix(line.size() + 1);
    }
    auto _ = ort::debug_write("\n");
    return {.added = {}, .listed = true};
}
} // namespace shell
