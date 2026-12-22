/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_COUNTER_SET_HPP
#define COUNTERS_COUNTER_SET_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>
#include <string_view>

#include <cstddef>

#include <counters/file_text.hpp>
#include <counters/group.hpp>
#include <counters/index.hpp>
#include <counters/reader.hpp>
#include <counters/table.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace counters {
/// The most a group's file takes: a line a counter, the name (at most MAX_NAME_BYTES), a space, the
/// value and a newline.
inline constexpr auto GROUP_TEXT_MAX = MAX_COUNTERS * (MAX_NAME_BYTES + 1 + RENDERED_VALUE_MAX + 1);

/// The kernel's counters as one object: the names (Index) and the counts they are the names of
/// (Reader). The index of a counter's descriptor is the place of its count, so a tree and a reader
/// that do not come from the same descriptor VMO and counts' VMO would give a counter another's
/// value; this builds both from one Layout, and asks the reader only for the counters of its own
/// tree: a counter or a group of another tree is a bug in the caller, not an input, and stops the
/// program.
///
/// The counts are the kernel's, read while its CPUs write them (see Reader), so a value is what the
/// counter held when it was read.
class CounterSet final {
  public:
    /// A set with no counters.
    constexpr CounterSet() = default;

    /// The tree is about 12 KB and its views point into it.
    CounterSet(CounterSet const &) = delete;
    auto operator=(CounterSet const &) -> CounterSet & = delete;

    /// Builds the tree of |layout|'s descriptors, forgetting what it held, and reads |counts|, the
    /// bytes of the counts' VMO, as the layout says. The tree is built where it is, since it is too
    /// large to hand around by value, and a refused build leaves the set empty. Refused with what
    /// Index::build() refuses, and InvArgs, naming one past the last descriptor, for counts that
    /// are not a stride a CPU. |layout|'s descriptors and |counts| must outlive the set.
    [[nodiscard]]
    auto build(Layout const &layout, std::span<std::byte const> counts)
        -> ustl::Result<void, BuildError>;

    [[nodiscard]]
    auto index() const -> Index const & {
        return m_index;
    }

    /// The value of |counter|, which must be of this set's tree.
    [[nodiscard]]
    auto value(Index::Counter counter) const -> i64;

    /// The file of |counter|, which must be of this set's tree: its value as write_counter_file()
    /// writes it, into |out|. Returns the text, a view of |out|; none when there is no room.
    [[nodiscard]]
    auto write_counter_file(Index::Counter counter, std::span<char> out) const
        -> ustl::Option<std::string_view>;

    /// The file of |group|, which must be of this set's tree: a line for each counter at or below
    /// it, as write_group_line() writes it, named from |group| ("vmo.create" in `dispatcher`), in
    /// the order of the tree. Written into |out|, which holds whole lines only: one that does not
    /// fit is left out, and so is every line after it. Returns the text, a view of |out|.
    [[nodiscard]]
    auto write_group_file(Index::Group group, std::span<char> out) const -> std::string_view;

  private:
    Index m_index;
    Reader m_reader;
};
} // namespace counters

#endif // #ifndef COUNTERS_COUNTER_SET_HPP
