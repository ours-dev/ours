/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SHELL_STATS_HPP
#define SHELL_STATS_HPP 1

#include <string_view>

namespace shell {
/// The `stats` built-in: prints the kernel's counters at or below the group |name|, or the one
/// counter |name|, as a table of whole names and values; every counter for "". A group may end in a dot, as Tab leaves it. The counters are read from /counters, so a shell with
/// no such directory says so.
auto show_stats(std::string_view name) -> void;

/// What Tab does to a `stats` line.
struct Completed {
    /// What to add at the end of the line. A view that lasts until the next call.
    std::string_view added;
    /// Whether the choices were printed, so that the prompt and the line are to be written again.
    bool listed;
};

/// Completes |typed|, the counter or group name at the end of a `stats` line: as far as the names it
/// can be agree, and when that adds nothing and there are several, prints them on a line of their
/// own.
[[nodiscard]]
auto complete_stats(std::string_view typed) -> Completed;
} // namespace shell

#endif // #ifndef SHELL_STATS_HPP
