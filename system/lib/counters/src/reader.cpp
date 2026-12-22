/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ranges>

#include <counters/reader.hpp>

namespace counters {
auto Reader::count(u32 const cpu, u32 const counter) const -> i64 {
    auto const offset = (usize{cpu} * m_stride_bytes) + (usize{counter} * sizeof(i64));
    auto const *word = reinterpret_cast<i64 const *>(m_counts.data() + offset);
    // The CPU that owns the word writes it while this reads, so the read is atomic, and nothing
    // else is ordered by it. The builtin, because the memory is mapped read only: std::atomic_ref
    // would need the word to be non-const, and its load of a const one does not compile.
    return __atomic_load_n(word, __ATOMIC_RELAXED);
}

auto Reader::value(u32 const counter, ours::CounterType const type) const -> i64 {
    if (m_cpu_count == 0) {
        return 0;
    }
    // The count of each CPU, read as the fold takes it: once, since a counter moves while it is
    // read and a second read of the same word could say something else.
    auto const per_cpu =
        std::views::iota(u32{0}, m_cpu_count) |
        std::views::transform([this, counter](u32 const cpu) { return count(cpu, counter); });
    return fold(type, per_cpu);
}
} // namespace counters
