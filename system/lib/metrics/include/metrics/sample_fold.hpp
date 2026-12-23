/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef METRICS_SAMPLE_FOLD_HPP
#define METRICS_SAMPLE_FOLD_HPP 1

#include <ours/metrics.hpp>

#include <algorithm>
#include <array>
#include <concepts>
#include <limits>
#include <ranges>

/// Pure data-oriented folding algorithms over ranges of per-shard metric samples.
///
/// Every fold is constexpr and decoupled from memory transport, so callers can fold live mapped
/// VMO views, copied snapshots, or compile-time test arrays with identical semantics.
namespace metrics {
template <typename Range, typename Value>
concept SampleRange =
    std::ranges::input_range<Range> && std::same_as<std::ranges::range_value_t<Range>, Value>;

/// Wrapping sum of monotonic counter shards.
template <SampleRange<i64> Range>
[[nodiscard]]
constexpr auto fold_counter(Range &&samples) -> i64 {
    auto const total = std::ranges::fold_left(samples, u64{0}, [](u64 const acc, i64 const part) {
        return acc + static_cast<u64>(part);
    });
    return static_cast<i64>(total);
}

/// Wrapping sum of gauge shards.
template <SampleRange<i64> Range>
[[nodiscard]]
constexpr auto fold_gauge(Range &&samples) -> i64 {
    return fold_counter(samples);
}

/// Merges two SummarySample values, preserving exact min/max even for real zero or all-negative
/// observations because emptiness is tracked explicitly via `count == 0`.
[[nodiscard]]
constexpr auto merge_summary(ours::metrics::SummarySample const &lhs,
                             ours::metrics::SummarySample const &rhs)
    -> ours::metrics::SummarySample {
    if (!lhs.has_observations()) {
        return rhs;
    }
    if (!rhs.has_observations()) {
        return lhs;
    }
    return ours::metrics::SummarySample{
        .count = lhs.count + rhs.count,
        .sum = static_cast<i64>(static_cast<u64>(lhs.sum) + static_cast<u64>(rhs.sum)),
        .min = std::min(lhs.min, rhs.min),
        .max = std::max(lhs.max, rhs.max),
    };
}

/// Folds a range of SummarySample shards into a single aggregate SummarySample.
template <SampleRange<ours::metrics::SummarySample> Range>
[[nodiscard]]
constexpr auto fold_summary(Range &&samples) -> ours::metrics::SummarySample {
    return std::ranges::fold_left(
        samples, ours::metrics::SummarySample{},
        [](ours::metrics::SummarySample const &acc, ours::metrics::SummarySample const &part) {
            return merge_summary(acc, part);
        });
}

// Compile-time invariants covering empty, zero-valued, and all-negative summary observations.
static_assert(fold_counter(std::array<i64, 3>{10, 5, 2}) == 17);
static_assert(fold_counter(std::array<i64, 2>{std::numeric_limits<i64>::max(), 1}) ==
              std::numeric_limits<i64>::min());
static_assert(!fold_summary(std::array<ours::metrics::SummarySample, 0>{}).has_observations());
static_assert(fold_summary(std::array{
                  ours::metrics::SummarySample{.count = 0, .sum = 0, .min = 0, .max = 0},
                  ours::metrics::SummarySample{.count = 2, .sum = -9, .min = -5, .max = -4}}) ==
              ours::metrics::SummarySample{.count = 2, .sum = -9, .min = -5, .max = -4});
static_assert(fold_summary(std::array{
                  ours::metrics::SummarySample{.count = 1, .sum = 0, .min = 0, .max = 0},
                  ours::metrics::SummarySample{.count = 1, .sum = 7, .min = 7, .max = 7}}) ==
              ours::metrics::SummarySample{.count = 2, .sum = 7, .min = 0, .max = 7});
} // namespace metrics

#endif // #ifndef METRICS_SAMPLE_FOLD_HPP
