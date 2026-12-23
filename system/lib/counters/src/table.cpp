/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <array>
#include <bit>

#include <counters/table.hpp>

namespace counters {
auto check_table(ours::CounterTable const &table, u64 const names_size, u64 const counts_size)
    -> ours::Status {
    using ours::Status;
    if (table.magic != ours::COUNTER_TABLE_MAGIC || table.version != ours::COUNTER_TABLE_VERSION) {
        return Status::InvArgs;
    }
    if (table.cpu_count == 0 || table.counter_count == 0 || table.counter_count > MAX_COUNTERS) {
        return Status::InvArgs;
    }
    // The counts of a CPU are at the front of its part, one 8-byte word each.
    if (u64{table.stride_bytes} < u64{table.counter_count} * sizeof(i64)) {
        return Status::InvArgs;
    }
    if (table.descriptors_offset != sizeof(ours::CounterTable)) {
        return Status::InvArgs;
    }
    auto const descriptors_end = u64{table.descriptors_offset} +
                                 (u64{table.counter_count} * sizeof(ours::CounterDescriptor));
    if (names_size < descriptors_end) {
        return Status::InvArgs;
    }
    if (counts_size != u64{table.cpu_count} * table.stride_bytes) {
        return Status::InvArgs;
    }
    return Status::Ok;
}

auto read_layout(std::span<std::byte const> const names, std::span<std::byte const> const counts)
    -> ustl::Result<Layout, ours::Status> {
    if (names.size() < sizeof(ours::CounterTable)) {
        return ustl::err(ours::Status::InvArgs);
    }
    // A copy of the table, since the VMO is the kernel's to keep and a copy is what is checked.
    std::array<std::byte, sizeof(ours::CounterTable)> bytes{};
    std::ranges::copy(names.first(bytes.size()), bytes.begin());
    auto const table = std::bit_cast<ours::CounterTable>(bytes);
    if (auto const status = check_table(table, names.size(), counts.size());
        status != ours::Status::Ok) {
        return ustl::err(status);
    }
    // The table was checked against the size of |names|, so these descriptors are all inside it.
    auto const *const first =
        reinterpret_cast<ours::CounterDescriptor const *>(names.data() + table.descriptors_offset);
    return ustl::ok(Layout{.table = table, .descriptors = {first, table.counter_count}});
}
} // namespace counters
