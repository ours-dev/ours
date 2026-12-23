/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_REGISTRY_HPP
#define COUNTERS_REGISTRY_HPP 1

#include <ours/counters.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <span>
#include <string_view>

#include <counters/group.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

/// A bounded, allocation-free registry for user-space services to publish custom structured
/// metrics using the same ABI v2 descriptor vocabulary (CounterType, CounterUnit, CounterFlags)
/// as kernel counters.
///
/// Each entry owns a single atomic 64-bit value slot and a fixed-size descriptor, so producers
/// can update metrics concurrently without locking while a higher-level metrics service reads or
/// exports them alongside the kernel's read-only VMO counters.
namespace counters {
struct MetricId {
    u32 index;

    friend constexpr auto operator==(MetricId const &, MetricId const &) -> bool = default;
};

template <usize Capacity = 64>
class MetricRegistry final {
  public:
    static_assert(Capacity > 0);

    constexpr MetricRegistry() = default;

    MetricRegistry(MetricRegistry const &) = delete;
    auto operator=(MetricRegistry const &) -> MetricRegistry & = delete;

    /// Registers a new metric described by |name|, |type|, |unit|, and |flags|.
    /// Returns InvArgs for empty/overlong names, AlreadyExists on duplicate names, and
    /// NoResource when the registry is full.
    [[nodiscard]]
    auto register_metric(std::string_view const name,
                         ours::CounterType const type = ours::CounterType::Sum,
                         ours::CounterUnit const unit = ours::CounterUnit::Count,
                         ours::CounterFlags const flags = ours::CounterFlags::Monotonic)
        -> ustl::Result<MetricId, ours::Status> {
        if (name.empty() || name.size() > MAX_NAME_BYTES || name.contains('/')) {
            return ustl::err(ours::Status::InvArgs);
        }
        auto const count = m_count.load(std::memory_order_acquire);
        for (usize i = 0; i < count; ++i) {
            if (name_of(m_descriptors[i]) == name) {
                return ustl::err(ours::Status::AlreadyExists);
            }
        }
        if (count >= Capacity) {
            return ustl::err(ours::Status::NoResource);
        }
        auto &desc = m_descriptors[count];
        desc = ours::CounterDescriptor{};
        for (usize i = 0; i < name.size(); ++i) {
            desc.name[i] = name[i];
        }
        desc.name[name.size()] = '\0';
        desc.type = type;
        desc.unit = unit;
        desc.flags = flags;
        m_values[count].store(0, std::memory_order_relaxed);
        m_count.store(count + 1, std::memory_order_release);
        return ustl::ok(MetricId{.index = static_cast<u32>(count)});
    }

    auto set(MetricId const id, i64 const value) -> void {
        if (id.index < m_count.load(std::memory_order_acquire)) {
            m_values[id.index].store(value, std::memory_order_relaxed);
        }
    }

    auto add(MetricId const id, i64 const delta) -> void {
        if (id.index < m_count.load(std::memory_order_acquire)) {
            m_values[id.index].fetch_add(delta, std::memory_order_relaxed);
        }
    }

    [[nodiscard]]
    auto value(MetricId const id) const -> ustl::Option<i64> {
        if (id.index >= m_count.load(std::memory_order_acquire)) {
            return ustl::none();
        }
        return ustl::some(m_values[id.index].load(std::memory_order_relaxed));
    }

    [[nodiscard]]
    auto count() const -> usize {
        return m_count.load(std::memory_order_acquire);
    }

    [[nodiscard]]
    auto descriptors() const -> std::span<ours::CounterDescriptor const> {
        return std::span{m_descriptors}.first(count());
    }

    [[nodiscard]]
    auto descriptor(MetricId const id) const -> ustl::Option<ours::CounterDescriptor> {
        if (id.index >= m_count.load(std::memory_order_acquire)) {
            return ustl::none();
        }
        return ustl::some(m_descriptors[id.index]);
    }

  private:
    static auto name_of(ours::CounterDescriptor const &desc) -> std::string_view {
        usize len = 0;
        while (len < sizeof(desc.name) && desc.name[len] != '\0') {
            ++len;
        }
        return std::string_view{desc.name, len};
    }

    std::array<ours::CounterDescriptor, Capacity> m_descriptors{};
    std::array<std::atomic<i64>, Capacity> m_values{};
    std::atomic<usize> m_count{0};
};
} // namespace counters

#endif // #ifndef COUNTERS_REGISTRY_HPP
