/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_TABLE_HPP
#define COUNTERS_TABLE_HPP 1

#include <ours/counters.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>

#include <counters/index.hpp>
#include <ustl/result.hpp>

namespace counters {
/// Checks the table at the front of the descriptor VMO against the two VMOs' sizes, before
/// anything is read at an offset the table gives: the magic and the version, at least one CPU and
/// between one and MAX_COUNTERS counters, a stride that holds a CPU's counts, the descriptors
/// right after the table and inside the names' VMO, and a counts' VMO of exactly one stride a CPU.
/// InvArgs for any of it wrong.
[[nodiscard]]
auto check_table(ours::CounterTable const &table, u64 names_size, u64 counts_size) -> ours::Status;

/// What the descriptor VMO says: its table, and the descriptors the table counts, which lie in the
/// bytes it was read from and are valid as long as those are.
struct Layout {
    ours::CounterTable table;
    std::span<ours::CounterDescriptor const> descriptors;
};

/// Reads the table at the front of |names|, the bytes of the descriptor VMO, checks it with
/// check_table() against the sizes of |names| and of |counts|, the bytes of the counts' VMO, and
/// finds the descriptors it counts. InvArgs for bytes too few for a table, and for any of what
/// check_table() refuses. |names| must be aligned for a descriptor, as a mapping is.
[[nodiscard]]
auto read_layout(std::span<std::byte const> names, std::span<std::byte const> counts)
    -> ustl::Result<Layout, ours::Status>;
} // namespace counters

#endif // #ifndef COUNTERS_TABLE_HPP
