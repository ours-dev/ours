/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef METRICS_ARENA_HPP
#define METRICS_ARENA_HPP 1

#include <ours/metrics.hpp>
#include <ours/status.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <span>
#include <string_view>

#include <ustl/option.hpp>
#include <ustl/result.hpp>

/// Data-oriented, zero-allocation metric arena with strongly typed OOP handles.
///
/// Storage is organized as flat parallel arrays (Structure-of-Arrays) matching the ABI layout of
/// <ours/metrics.hpp>: descriptors live in one contiguous span, samples live in another.
/// Callers receive kind-specific handles (`CounterHandle`, `GaugeHandle`, `SummaryHandle`), so
/// mismatched operations (e.g. recording a latency sample into a counter) fail to compile.
namespace metrics {
struct MetricId {
    u32 index = 0;
    u32 sample_offset = 0;

    constexpr auto operator==(MetricId const &) const -> bool = default;
};

struct ShardIndex {
    u32 value = 0;

    constexpr auto operator==(ShardIndex const &) const -> bool = default;
};

using LabelView = std::pair<std::string_view, std::string_view>;

struct MetricSpec {
    std::string_view name;
    ours::metrics::MetricUnit unit = ours::metrics::MetricUnit::Count;
    std::span<LabelView const> labels{};
};

/// Non-owning typed handles bound to a MetricArena slot.
template <typename SampleStorage>
class MetricHandleBase {
  public:
    [[nodiscard]]
    constexpr auto id() const -> MetricId {
        return m_id;
    }

  protected:
    constexpr MetricHandleBase(MetricId const id, SampleStorage *const slot)
        : m_id(id), m_slot(slot) {}

    [[nodiscard]]
    constexpr auto slot() const -> SampleStorage * {
        return m_slot;
    }

  private:
    MetricId m_id{};
    SampleStorage *m_slot = nullptr;
};

class CounterHandle final: public MetricHandleBase<std::atomic<i64>> {
  public:
    using MetricHandleBase::MetricHandleBase;

    auto add(i64 const delta) const -> void {
        if (delta > 0 && slot() != nullptr) {
            slot()->fetch_add(delta, std::memory_order_relaxed);
        }
    }

    auto increment() const -> void {
        add(1);
    }

    [[nodiscard]]
    auto load() const -> i64 {
        return slot() == nullptr ? 0 : slot()->load(std::memory_order_relaxed);
    }
};

class GaugeHandle final: public MetricHandleBase<std::atomic<i64>> {
  public:
    using MetricHandleBase::MetricHandleBase;

    auto set(i64 const value) const -> void {
        if (slot() != nullptr) {
            slot()->store(value, std::memory_order_relaxed);
        }
    }

    auto add(i64 const delta) const -> void {
        if (slot() != nullptr) {
            slot()->fetch_add(delta, std::memory_order_relaxed);
        }
    }

    [[nodiscard]]
    auto load() const -> i64 {
        return slot() == nullptr ? 0 : slot()->load(std::memory_order_relaxed);
    }
};

/// Single-writer / concurrent-reader summary observation slot with explicit `count == 0`
/// emptiness tracking (no sentinel value collision with 0 or negative observations).
class SummarySlot final {
  public:
    constexpr SummarySlot() = default;

    auto observe(i64 const value) -> void {
        auto const count = m_count.load(std::memory_order_relaxed);
        if (count == 0) {
            m_sum.store(value, std::memory_order_relaxed);
            m_min.store(value, std::memory_order_relaxed);
            m_max.store(value, std::memory_order_relaxed);
            m_count.store(1, std::memory_order_release);
            return;
        }
        m_sum.fetch_add(value, std::memory_order_relaxed);
        if (value < m_min.load(std::memory_order_relaxed)) {
            m_min.store(value, std::memory_order_relaxed);
        }
        if (value > m_max.load(std::memory_order_relaxed)) {
            m_max.store(value, std::memory_order_relaxed);
        }
        m_count.store(count + 1, std::memory_order_release);
    }

    [[nodiscard]]
    auto snapshot() const -> ours::metrics::SummarySample {
        auto const count = m_count.load(std::memory_order_acquire);
        if (count == 0) {
            return {};
        }
        return ours::metrics::SummarySample{
            .count = count,
            .sum = m_sum.load(std::memory_order_relaxed),
            .min = m_min.load(std::memory_order_relaxed),
            .max = m_max.load(std::memory_order_relaxed),
        };
    }

  private:
    std::atomic<u64> m_count{0};
    std::atomic<i64> m_sum{0};
    std::atomic<i64> m_min{0};
    std::atomic<i64> m_max{0};
};

class SummaryHandle final: public MetricHandleBase<SummarySlot> {
  public:
    using MetricHandleBase::MetricHandleBase;

    auto observe(i64 const value) const -> void {
        if (slot() != nullptr) {
            slot()->observe(value);
        }
    }

    [[nodiscard]]
    auto snapshot() const -> ours::metrics::SummarySample {
        return slot() == nullptr ? ours::metrics::SummarySample{} : slot()->snapshot();
    }
};

/// Bounded, zero-allocation metric arena for a single shard producer.
template <usize MaxMetrics = 64, usize MaxScalars = 64, usize MaxSummaries = 32>
class MetricArena final {
  public:
    constexpr MetricArena() = default;

    MetricArena(MetricArena const &) = delete;
    auto operator=(MetricArena const &) -> MetricArena & = delete;

    [[nodiscard]]
    auto register_counter(MetricSpec const &spec) -> ustl::Result<CounterHandle, ours::Status> {
        auto const id = allocate_descriptor(spec, ours::metrics::MetricKind::Counter,
                                            m_scalar_count, MaxScalars, sizeof(i64));
        if (id.is_err()) {
            return ustl::err(id.unwrap_err());
        }
        auto &slot = m_scalars[id->sample_offset];
        slot.store(0, std::memory_order_relaxed);
        return ustl::ok(CounterHandle{id.unwrap(), &slot});
    }

    [[nodiscard]]
    auto register_gauge(MetricSpec const &spec) -> ustl::Result<GaugeHandle, ours::Status> {
        auto const id = allocate_descriptor(spec, ours::metrics::MetricKind::Gauge, m_scalar_count,
                                            MaxScalars, sizeof(i64));
        if (id.is_err()) {
            return ustl::err(id.unwrap_err());
        }
        auto &slot = m_scalars[id->sample_offset];
        slot.store(0, std::memory_order_relaxed);
        return ustl::ok(GaugeHandle{id.unwrap(), &slot});
    }

    [[nodiscard]]
    auto register_summary(MetricSpec const &spec) -> ustl::Result<SummaryHandle, ours::Status> {
        auto const id =
            allocate_descriptor(spec, ours::metrics::MetricKind::Summary, m_summary_count,
                                MaxSummaries, sizeof(ours::metrics::SummarySample));
        if (id.is_err()) {
            return ustl::err(id.unwrap_err());
        }
        auto &slot = m_summaries[id->sample_offset];
        return ustl::ok(SummaryHandle{id.unwrap(), &slot});
    }

    [[nodiscard]]
    auto descriptors() const -> std::span<ours::metrics::MetricDescriptor const> {
        return std::span{m_descriptors}.first(m_metric_count);
    }

    [[nodiscard]]
    auto generation() const -> u32 {
        return m_generation;
    }

    [[nodiscard]]
    auto header() const -> ours::metrics::SchemaHeader {
        return ours::metrics::SchemaHeader{
            .magic = ours::metrics::SCHEMA_MAGIC,
            .version = ours::metrics::SCHEMA_VERSION,
            .generation = m_generation,
            .shard_count = 1,
            .shard_stride_bytes = static_cast<u32>(
                (MaxScalars * sizeof(i64)) + (MaxSummaries * sizeof(ours::metrics::SummarySample))),
            .metric_count = static_cast<u32>(m_metric_count),
            .descriptors_offset = sizeof(ours::metrics::SchemaHeader),
        };
    }

    [[nodiscard]]
    auto find(std::string_view const name) const -> ustl::Option<ours::metrics::MetricDescriptor> {
        auto const range = descriptors();
        auto const it = std::ranges::find_if(
            range, [name](auto const &desc) { return desc.name.view() == name; });
        if (it == range.end()) {
            return ustl::none();
        }
        return ustl::some(*it);
    }

  private:
    [[nodiscard]]
    auto allocate_descriptor(MetricSpec const &spec, ours::metrics::MetricKind const kind,
                             usize &slot_cursor, usize const slot_capacity, usize const elem_bytes)
        -> ustl::Result<MetricId, ours::Status> {
        using ours::Status;
        if (spec.name.empty() || !ours::metrics::FixedString<48>::try_from(spec.name) ||
            spec.labels.size() > 2) {
            return ustl::err(Status::InvArgs);
        }
        if (m_metric_count >= MaxMetrics || slot_cursor >= slot_capacity) {
            return ustl::err(Status::NoResource);
        }
        if (find(spec.name).is_some()) {
            return ustl::err(Status::AlreadyExists);
        }

        ours::metrics::MetricDescriptor desc{};
        desc.name = ours::metrics::FixedString<48>::from(spec.name);
        desc.kind = kind;
        desc.unit = spec.unit;
        desc.label_count = static_cast<u8>(spec.labels.size());
        desc.sample_offset = static_cast<u32>(slot_cursor * elem_bytes);
        for (usize i = 0; i < spec.labels.size(); ++i) {
            auto const &[k, v] = spec.labels[i];
            if (k.empty() || !ours::metrics::FixedString<16>::try_from(k) ||
                !ours::metrics::FixedString<16>::try_from(v)) {
                return ustl::err(Status::InvArgs);
            }
            desc.labels[i] = ours::metrics::MetricLabel{
                .key = ours::metrics::FixedString<16>::from(k),
                .value = ours::metrics::FixedString<16>::from(v),
            };
        }

        auto const slot_index = slot_cursor++;
        auto const metric_index = m_metric_count++;
        m_descriptors[metric_index] = desc;
        m_generation += 1;
        return ustl::ok(MetricId{.index = static_cast<u32>(metric_index),
                                 .sample_offset = static_cast<u32>(slot_index)});
    }

    std::array<ours::metrics::MetricDescriptor, MaxMetrics> m_descriptors{};
    std::array<std::atomic<i64>, MaxScalars> m_scalars{};
    std::array<SummarySlot, MaxSummaries> m_summaries{};
    usize m_metric_count = 0;
    usize m_scalar_count = 0;
    usize m_summary_count = 0;
    u32 m_generation = 0;
};
} // namespace metrics

#endif // #ifndef METRICS_ARENA_HPP
