/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_CLIENT_HPP
#define COUNTERS_CLIENT_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>
#include <string_view>

#include <counters/completions.hpp>
#include <counters/file_text.hpp>
#include <counters/ids.hpp>
#include <counters/path.hpp>
#include <ustl/result.hpp>

namespace counters {
/// The kernel's counters as a program reads them through the directory `counters` that
/// //system/service/counters serves: a counter by its name or by its enumerator, a whole group at
/// a time, and the completions of a prefix. The program needs that directory in its namespace and
/// nothing else, so the capability to read the counters is the directory's, and a directory
/// narrowed to one group (`counters/schedule`, mounted at a path of the program's own) reads that
/// group alone: this client has the mount's path and no more.
///
/// It keeps nothing but the mount's name. Each call is an Open and the reads that follow, so a
/// value is the counter's when it is read, and no two calls read at one instant.
///
/// Errors are the directory's: NotFound for a name the tree does not have, NotFile for the name of
/// a group where a counter was wanted, NotDir for the name of a counter where a group was, and
/// whatever the open and the reads answer when the directory is not there.
class Client final {
  public:
    /// Where a program's manifest mounts the directory, if it does not say otherwise.
    static constexpr auto DEFAULT_MOUNT = std::string_view{"/counters"};

    /// |mount| is the path of the directory in the program's namespace, kept as a view, so it must
    /// outlive the client.
    explicit constexpr Client(std::string_view const mount = DEFAULT_MOUNT) : m_mount(mount) {}

    /// The value of the counter |name|, dotted as the kernel names it ("schedule.steals").
    [[nodiscard]]
    auto value(std::string_view name) const -> ustl::Result<i64, ours::Status>;

    /// The value of |counter|, by the name the kernel defines it under: NotFound when this kernel
    /// has no such counter.
    [[nodiscard]]
    auto value(Counter counter) const -> ustl::Result<i64, ours::Status>;

    /// The file of the group |group| ("" for every counter), read into |buffer| and checked: a line
    /// a counter at or below it, named from the group. The lines are views into |buffer|.
    /// BufferTooSmall when |buffer| holds less than the whole, which is then not a partial answer,
    /// and InvArgs for text that is not a group's file. One call is one pass over the group.
    [[nodiscard]]
    auto read_group(std::string_view group, std::span<char> buffer) const
        -> ustl::Result<GroupText, ours::Status>;

    /// What |prefix| completes to, written into |buffer|: the names the directory of its group
    /// lists that begin the word after its last dot. NotFound when the prefix runs through a group
    /// that is not there. The result is a view of |buffer|.
    [[nodiscard]]
    auto complete(std::string_view prefix, std::span<char> buffer) const
        -> ustl::Result<Completions, ours::Status>;

  private:
    std::string_view m_mount;
};
} // namespace counters

#endif // #ifndef COUNTERS_CLIENT_HPP
