/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef METRICSD_REGISTRY_HPP
#define METRICSD_REGISTRY_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <string_view>

#include <prot/metrics.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

/// Data-oriented, zero-allocation producer registry for metricsd.
///
/// Stores producer state in parallel Structure-of-Arrays slots (SoA), keeping hot lookup/list
/// scans contiguous in cache while exposing strongly typed value records to callers.
namespace metricsd {
struct Registration {
    prot::metrics::Namespace ns{};
    prot::metrics::VmoPair vmos{};
    u32 generation = 0;
    u32 metric_count = 0;
};

struct Subscription {
    prot::metrics::VmoPair vmos{};
    u32 generation = 0;
};

template <usize MaxProducers = 32>
class ProducerRegistry final {
  public:
    static_assert(MaxProducers > 0);

    /// Optional callback invoked when a registered slot is removed so the owning service can
    /// close its retained duplicate VMO handles without coupling registry logic to syscalls.
    using ReleaseVmosFn = auto (*)(prot::metrics::VmoPair) -> void;

    explicit constexpr ProducerRegistry(ReleaseVmosFn const release_vmos = nullptr)
        : m_release_vmos(release_vmos) {}

    ProducerRegistry(ProducerRegistry const &) = delete;
    auto operator=(ProducerRegistry const &) -> ProducerRegistry & = delete;

    [[nodiscard]]
    auto register_producer(Registration const &reg)
        -> ustl::Result<prot::metrics::ProducerId, ours::Status> {
        using ours::Status;
        if (reg.ns.empty() || !reg.ns.is_terminated() || !reg.vmos.complete()) {
            return ustl::err(Status::InvArgs);
        }
        if (find_slot_by_namespace(reg.ns.view()).is_some()) {
            return ustl::err(Status::AlreadyExists);
        }
        auto const free_slot = find_free_slot();
        if (free_slot.is_none()) {
            return ustl::err(Status::NoResource);
        }

        auto const slot = *free_slot;
        auto const id = prot::metrics::ProducerId{.value = m_next_id++};
        if (m_next_id == 0) {
            m_next_id = 1;
        }
        m_active[slot] = true;
        m_ids[slot] = id;
        m_namespaces[slot] = reg.ns;
        m_generations[slot] = reg.generation;
        m_metric_counts[slot] = reg.metric_count;
        m_vmos[slot] = reg.vmos;
        m_count += 1;
        return ustl::ok(id);
    }

    auto unregister_producer(prot::metrics::ProducerId const id) -> ours::Status {
        auto const slot = find_slot_by_id(id);
        if (slot.is_none()) {
            return ours::Status::NotFound;
        }
        clear_slot(*slot);
        return ours::Status::Ok;
    }

    [[nodiscard]]
    auto lookup(prot::metrics::ProducerId const id) const -> ustl::Option<Subscription> {
        auto const slot = find_slot_by_id(id);
        if (slot.is_none()) {
            return ustl::none();
        }
        return ustl::some(Subscription{
            .vmos = m_vmos[*slot],
            .generation = m_generations[*slot],
        });
    }

    /// Writes ProducerInfo records whose namespace starts with |prefix| (empty matches all) into
    /// |out|, returning the populated prefix span.
    [[nodiscard]]
    auto list(std::string_view const prefix, std::span<prot::metrics::ProducerInfo> const out) const
        -> std::span<prot::metrics::ProducerInfo> {
        usize written = 0;
        for (usize slot = 0; slot < MaxProducers && written < out.size(); ++slot) {
            if (!m_active[slot]) {
                continue;
            }
            if (!prefix.empty() && !m_namespaces[slot].view().starts_with(prefix)) {
                continue;
            }
            out[written++] = prot::metrics::ProducerInfo{
                .id = m_ids[slot],
                .generation = m_generations[slot],
                .metric_count = m_metric_counts[slot],
                .ns = m_namespaces[slot],
            };
        }
        return out.first(written);
    }

    [[nodiscard]]
    auto count() const -> usize {
        return m_count;
    }

  private:
    [[nodiscard]]
    auto find_free_slot() const -> ustl::Option<usize> {
        auto const it = std::ranges::find(m_active, false);
        if (it == m_active.end()) {
            return ustl::none();
        }
        return ustl::some(static_cast<usize>(it - m_active.begin()));
    }

    [[nodiscard]]
    auto find_slot_by_namespace(std::string_view const ns) const -> ustl::Option<usize> {
        for (usize slot = 0; slot < MaxProducers; ++slot) {
            if (m_active[slot] && m_namespaces[slot].view() == ns) {
                return ustl::some(slot);
            }
        }
        return ustl::none();
    }

    [[nodiscard]]
    auto find_slot_by_id(prot::metrics::ProducerId const id) const -> ustl::Option<usize> {
        if (!id.valid()) {
            return ustl::none();
        }
        for (usize slot = 0; slot < MaxProducers; ++slot) {
            if (m_active[slot] && m_ids[slot] == id) {
                return ustl::some(slot);
            }
        }
        return ustl::none();
    }

    auto clear_slot(usize const slot) -> void {
        auto const old_vmos = m_vmos[slot];
        m_active[slot] = false;
        m_ids[slot] = {};
        m_namespaces[slot] = {};
        m_generations[slot] = 0;
        m_metric_counts[slot] = 0;
        m_vmos[slot] = {};
        m_count -= 1;
        if (m_release_vmos != nullptr) {
            m_release_vmos(old_vmos);
        }
    }

    ReleaseVmosFn m_release_vmos = nullptr;
    std::array<bool, MaxProducers> m_active{};
    std::array<prot::metrics::ProducerId, MaxProducers> m_ids{};
    std::array<prot::metrics::Namespace, MaxProducers> m_namespaces{};
    std::array<u32, MaxProducers> m_generations{};
    std::array<u32, MaxProducers> m_metric_counts{};
    std::array<prot::metrics::VmoPair, MaxProducers> m_vmos{};
    usize m_count = 0;
    u32 m_next_id = 1;
};
} // namespace metricsd

#endif // #ifndef METRICSD_REGISTRY_HPP
