/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_READER_HPP
#define COUNTERS_READER_HPP 1

#include <ours/counters.hpp>
#include <ours/types.hpp>

#include <algorithm>
#include <concepts>
#include <limits>
#include <ranges>
#include <span>

#include <cstddef>

namespace counters {
/// The value of a counter, from the counts of every CPU as <ours/counters.hpp> lays them out: the
/// count of counter i on CPU c is the 8-byte word at c * stride + i * 8. The memory is the kernel's
/// own, mapped read only, and its CPUs write it while it is read; each word is read whole, so a
/// value is one the count really had, and no two counters or CPUs are read at one instant.
class Reader final {
  public:
    /// A reader of nothing: every value is 0.
    constexpr Reader() = default;

    /// |counts| is the mapped counts, which must stay mapped, be aligned for an 8-byte word and be
    /// |cpu_count| strides of |stride_bytes| long, each at least 8 times the counters there are
    /// (check_table() says so of the kernel's).
    constexpr Reader(std::span<std::byte const> const counts, u32 const cpu_count,
                     u32 const stride_bytes)
        : m_counts(counts), m_cpu_count(cpu_count), m_stride_bytes(stride_bytes) {}

    /// The value of counter |counter| of |type|: the sum of the CPUs' counts for a Sum; for a Min
    /// the least of those that are not 0, since a CPU that never touched a Min reads 0, and 0 when
    /// no CPU did; for a Max the greatest. A sum wraps around rather than overflowing.
    [[nodiscard]]
    auto value(u32 counter, ours::CounterType type) const -> i64;

    /// What the counts of one counter, one from each CPU, add up to as |type|: the wrapping sum for
    /// a Sum; for a Min the least of those that are not 0, since a CPU that never touched a Min
    /// reads 0, and 0 when none did; for a Max the greatest. 0 for no counts at all. It is
    /// arithmetic on values, apart from the memory they were read from, so it is checked where it
    /// is compiled.
    template <std::ranges::input_range Counts>
        requires std::ranges::sized_range<Counts> &&
                 std::same_as<std::ranges::range_value_t<Counts>, i64>
    [[nodiscard]]
    static constexpr auto fold(ours::CounterType const type, Counts &&counts) -> i64 {
        if (std::ranges::size(counts) == 0) {
            return 0;
        }
        switch (type) {
            case ours::CounterType::Sum: {
                auto const wrapping_sum =
                    std::ranges::fold_left(counts, u64{0}, [](u64 const sum, i64 const part) {
                        return sum + static_cast<u64>(part);
                    });
                return static_cast<i64>(wrapping_sum);
            }
            case ours::CounterType::Min:
                // 0 is "no CPU has set one", so the least of the rest starts from the first of them.
                return std::ranges::fold_left(counts, i64{0}, [](i64 const least, i64 const part) {
                    if (part == 0) {
                        return least;
                    }
                    if (least == 0) {
                        return part;
                    }
                    return std::min(least, part);
                });
            case ours::CounterType::Max:
                return std::ranges::fold_left(
                    counts, std::numeric_limits<i64>::min(),
                    [](i64 const greatest, i64 const part) { return std::max(greatest, part); });
        }
        return 0;
    }

  private:
    [[nodiscard]]
    auto count(u32 cpu, u32 counter) const -> i64;

    std::span<std::byte const> m_counts;
    u32 m_cpu_count = 0;
    u32 m_stride_bytes = 0;
};

} // namespace counters

#endif // #ifndef COUNTERS_READER_HPP
