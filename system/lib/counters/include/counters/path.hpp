/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_PATH_HPP
#define COUNTERS_PATH_HPP 1

#include <ours/types.hpp>

#include <span>
#include <string_view>

#include <ustl/option.hpp>

/// Where the files of the counters directory (`counters`, served by //system/service/counters) are
/// in a client's namespace: a counter is a file at the path its dotted name makes, a group is a
/// directory, and each directory has the file that reads the whole group it is.
namespace counters {
/// The most characters of a path these build, and so the buffer a caller gives them: a mount, the
/// segments of a name of at most 62 characters, and the group file's name.
inline constexpr auto MAX_PATH_BYTES = usize{192};

/// The path of the file the counter |dotted| is below |mount|, the directory the counters are
/// mounted at in the client's namespace: each dot a slash, "schedule.steals" at
/// "/counters/schedule/steals". Written into |out| and returned as the piece that holds it. None
/// for a name with an empty segment or a '/', or one that does not fit.
[[nodiscard]]
auto counter_path(std::string_view mount, std::string_view dotted, std::span<char> out)
    -> ustl::Option<std::string_view>;

/// The path of the file that reads the whole group |group| ("" for every counter):
/// "/counters/dispatcher/vmo/.group" for "dispatcher.vmo". As counter_path() answers.
[[nodiscard]]
auto group_path(std::string_view mount, std::string_view group, std::span<char> out)
    -> ustl::Option<std::string_view>;

/// The path of the directory the group |group| is ("" for the mount itself), to list for
/// completions. As counter_path() answers.
[[nodiscard]]
auto directory_path(std::string_view mount, std::string_view group, std::span<char> out)
    -> ustl::Option<std::string_view>;
} // namespace counters

#endif // #ifndef COUNTERS_PATH_HPP
