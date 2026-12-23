/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_METRICS_HPP
#define OURS_METRICS_HPP 1

#include <ours/types.hpp>

#include <algorithm>
#include <array>
#include <compare>
#include <string_view>
#include <type_traits>

#include <cstddef>

/// Shared-memory ABI for the multi-producer metrics system (Producer -> metricsd -> Client).
///
/// Every producer (the kernel or a user-space service) owns a pair of VMOs exposed read-only:
///   - schema VMO: SchemaHeader followed by MetricDescriptor entries;
///   - data VMO:   shard_count contiguous shards, each shard_stride_bytes long, holding aligned
///                 8-byte scalars (Counter / Gauge) or 32-byte SummarySample slots.
///
/// Strings and tags are wrapped in FixedString<N> value objects so ABI layouts stay trivially
/// copyable and fixed-size without exposing raw C strings to callers.
namespace ours::metrics {
inline constexpr auto SCHEMA_MAGIC = u32{0x4d54'5243}; // "CRTM"
inline constexpr auto SCHEMA_VERSION = u32{1};

/// Fixed-capacity, NUL-terminated value string suitable for shared-memory ABI layouts.
template <usize Capacity>
class FixedString final {
  public:
    static_assert(Capacity >= 2);

    constexpr FixedString() = default;

    [[nodiscard]]
    static constexpr auto from(std::string_view const text) -> FixedString {
        FixedString out{};
        auto const len = std::min(text.size(), max_length());
        std::ranges::copy(text.substr(0, len), out.m_storage.begin());
        out.m_storage[len] = '\0';
        return out;
    }

    [[nodiscard]]
    static constexpr auto try_from(std::string_view const text) -> bool {
        return text.size() <= max_length() && !text.contains('\0');
    }

    [[nodiscard]]
    static constexpr auto max_length() -> usize {
        return Capacity - 1;
    }

    [[nodiscard]]
    constexpr auto view() const -> std::string_view {
        auto const it = std::ranges::find(m_storage, '\0');
        return std::string_view{m_storage.begin(), it};
    }

    [[nodiscard]]
    constexpr auto is_terminated() const -> bool {
        return std::ranges::find(m_storage, '\0') != m_storage.end();
    }

    [[nodiscard]]
    constexpr auto empty() const -> bool {
        return m_storage[0] == '\0';
    }

    [[nodiscard]]
    constexpr auto operator==(FixedString const &other) const -> bool {
        return view() == other.view();
    }

    [[nodiscard]]
    constexpr auto operator<=>(FixedString const &other) const -> std::strong_ordering {
        return view() <=> other.view();
    }

    [[nodiscard]]
    constexpr auto raw() const -> std::array<char, Capacity> const & {
        return m_storage;
    }

  private:
    std::array<char, Capacity> m_storage{};
};

enum class MetricKind : u8 {
    Counter = 0, ///< Monotonic cumulative accumulator (safe for rate/delta).
    Gauge = 1,   ///< Point-in-time value (may increase or decrease).
    Summary = 2, ///< Aggregated observation slot: {count, sum, min, max}.
};

enum class MetricUnit : u8 {
    Count = 0,
    Nanoseconds = 1,
    Bytes = 2,
};

struct MetricLabel {
    FixedString<16> key{};
    FixedString<16> value{};

    [[nodiscard]]
    constexpr auto empty() const -> bool {
        return key.empty();
    }

    constexpr auto operator==(MetricLabel const &) const -> bool = default;
};
static_assert(sizeof(MetricLabel) == 32);

struct MetricDescriptor {
    FixedString<48> name{};
    MetricKind kind = MetricKind::Counter;
    MetricUnit unit = MetricUnit::Count;
    u8 label_count = 0;
    u8 reserved = 0;
    u32 sample_offset = 0;
    std::array<MetricLabel, 2> labels{};

    constexpr auto operator==(MetricDescriptor const &) const -> bool = default;
};
static_assert(sizeof(MetricDescriptor) == 120);

struct SchemaHeader {
    u32 magic = SCHEMA_MAGIC;
    u32 version = SCHEMA_VERSION;
    u32 generation = 0;
    u32 shard_count = 0;
    u32 shard_stride_bytes = 0;
    u32 metric_count = 0;
    u32 descriptors_offset = 0;
};
static_assert(sizeof(SchemaHeader) == 28);

/// Summary observation slot. Uses `count == 0` to represent "never observed", eliminating the
/// class of bugs where business value `0` is confused with an uninitialized slot.
struct SummarySample {
    u64 count = 0;
    i64 sum = 0;
    i64 min = 0;
    i64 max = 0;

    [[nodiscard]]
    constexpr auto has_observations() const -> bool {
        return count != 0;
    }

    constexpr auto operator==(SummarySample const &) const -> bool = default;
};
static_assert(sizeof(SummarySample) == 32);

static_assert(std::is_trivially_copyable_v<MetricLabel>);
static_assert(std::is_trivially_copyable_v<MetricDescriptor>);
static_assert(std::is_trivially_copyable_v<SchemaHeader>);
static_assert(std::is_trivially_copyable_v<SummarySample>);
} // namespace ours::metrics

#endif // #ifndef OURS_METRICS_HPP
