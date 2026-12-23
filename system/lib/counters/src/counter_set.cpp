/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <array>

#include <counters/counter_set.hpp>

namespace counters {
namespace {
    /// Whether what the table says of the counts is what |counts| holds and the descriptors it
    /// says it has are the ones given: a stride that has a word for every counter, and one stride
    /// for each CPU and no more.
    auto is_consistent(Layout const &layout, std::span<std::byte const> const counts) -> bool {
        auto const &table = layout.table;
        return layout.descriptors.size() == table.counter_count &&
               u64{table.stride_bytes} >= u64{table.counter_count} * sizeof(i64) &&
               counts.size() == u64{table.cpu_count} * table.stride_bytes;
    }
} // namespace

auto CounterSet::build(Layout const &layout, std::span<std::byte const> const counts)
    -> ustl::Result<void, BuildError> {
    m_reader = Reader{};
    if (!is_consistent(layout, counts)) {
        m_index.clear();
        return ustl::err(
            BuildError{.status = ours::Status::InvArgs, .descriptor = layout.descriptors.size()});
    }
    if (auto const built = m_index.build(layout.descriptors); built.is_err()) {
        return built;
    }
    m_reader = Reader{counts, layout.table.cpu_count, layout.table.stride_bytes};
    return ustl::ok();
}

auto CounterSet::value(Index::Counter const counter) const -> i64 {
    if (!counter.is_of(m_index)) {
        // A counter of another tree names a place in another set of counts, and no value read from
        // this one is its own.
        __builtin_trap();
    }
    return m_reader.value(counter.index(), counter.type());
}

auto CounterSet::write_counter_file(Index::Counter const counter, std::span<char> const out) const
    -> ustl::Option<std::string_view> {
    return counters::write_counter_file(value(counter), out);
}

auto CounterSet::write_group_file(Index::Group const group, std::span<char> const out) const
    -> std::string_view {
    if (!group.is_of(m_index)) {
        __builtin_trap();
    }
    auto written = usize{0};
    for (auto const counter: group.counters()) {
        std::array<char, MAX_NAME_BYTES> name{};
        // A counter of the group has a name from it, and no name is longer than the longest.
        auto const relative = group.relative_name(counter, name);
        auto const line = write_group_line(*relative, value(counter), out.subspan(written));
        if (line.is_none()) {
            break;
        }
        written += line->size();
    }
    return {out.data(), written};
}
} // namespace counters
