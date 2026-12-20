/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef ECS_CAP_SOA_POOL_HPP
#define ECS_CAP_SOA_POOL_HPP 1

#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <expected>
#include <tuple>
#include <type_traits>
#include <utility>

#include <ecs_cap/entity_id.hpp>
#include <ecs_cap/quota_pool.hpp>

namespace ecs_cap {
/// Structure-of-Arrays (SoA) kernel object pool backed by explicit quota accounting.
///
/// Each component type occupies its own contiguous array so hot lookups touch only the requested
/// column and the generation array, avoiding pointer chasing and false sharing with cold metadata.
template <typename Tag, usize Capacity, typename... Components>
class SoaObjectPool final {
  public:
    static_assert(Capacity > 0 && Capacity <= 0xFFFF'FFFFull);
    static_assert(sizeof...(Components) > 0);

    constexpr SoaObjectPool() = default;

    SoaObjectPool(SoaObjectPool const &) = delete;
    auto operator=(SoaObjectPool const &) -> SoaObjectPool & = delete;

    /// Charges |quota| in |ledger| and initializes all component columns of a free slot.
    template <usize LedgerCap, typename... InitArgs>
        requires(sizeof...(InitArgs) == sizeof...(Components))
    [[nodiscard]]
    auto allocate(QuotaLedger<LedgerCap> &ledger, QuotaId const quota, InitArgs &&...args) noexcept
        -> std::expected<EntityId<Tag>, Err> {
        if (auto const charged = ledger.try_charge(quota); !charged.has_value()) {
            return std::unexpected(charged.error());
        }

        for (u32 i = 0; i < static_cast<u32>(Capacity); ++i) {
            auto gen = m_generations[i].load(std::memory_order_relaxed);
            if ((gen & 1u) != 0u) {
                continue;
            }
            if (m_generations[i].compare_exchange_strong(gen, gen + 1u, std::memory_order_acq_rel,
                                                         std::memory_order_relaxed)) {
                m_owners[i] = quota;
                write_columns(i, std::forward<InitArgs>(args)...);
                m_live_count.fetch_add(1u, std::memory_order_relaxed);
                return EntityId<Tag>{.index = i, .generation = gen + 1u};
            }
        }

        ledger.refund(quota);
        return std::unexpected(Err::PoolFull);
    }

    /// Resolves a mutable pointer to |Component| for |id| after verifying generation liveness.
    template <typename Component>
    [[nodiscard]]
    auto column(EntityId<Tag> const id) noexcept -> std::expected<Component *, Err> {
        if (!id.alive() || id.index >= Capacity) {
            return std::unexpected(Err::InvalidId);
        }
        if (m_generations[id.index].load(std::memory_order_acquire) != id.generation) {
            return std::unexpected(Err::InvalidId);
        }
        return &std::get<std::array<Component, Capacity>>(m_columns)[id.index];
    }

    /// Resolves a const pointer to |Component| for |id| after verifying generation liveness.
    template <typename Component>
    [[nodiscard]]
    auto column(EntityId<Tag> const id) const noexcept -> std::expected<Component const *, Err> {
        if (!id.alive() || id.index >= Capacity) {
            return std::unexpected(Err::InvalidId);
        }
        if (m_generations[id.index].load(std::memory_order_acquire) != id.generation) {
            return std::unexpected(Err::InvalidId);
        }
        return &std::get<std::array<Component, Capacity>>(m_columns)[id.index];
    }

    /// Destroys |id|, clears its component columns, advances generation to the next even number,
    /// and refunds its owning quota pool.
    template <usize LedgerCap>
    [[nodiscard]]
    auto destroy(QuotaLedger<LedgerCap> &ledger, EntityId<Tag> const id) noexcept
        -> std::expected<void, Err> {
        if (!id.alive() || id.index >= Capacity) {
            return std::unexpected(Err::InvalidId);
        }
        auto expected = id.generation;
        if (!m_generations[id.index].compare_exchange_strong(
                expected, expected + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return std::unexpected(Err::InvalidId);
        }
        auto const owner = m_owners[id.index];
        m_owners[id.index] = QuotaId{};
        reset_columns(id.index);
        m_live_count.fetch_sub(1u, std::memory_order_relaxed);
        ledger.refund(owner);
        return {};
    }

    /// Reclaims every live slot backed by a revoked quota node in one contiguous O(N) sweep,
    /// invoking |on_reclaimed| with each reclaimed slot index before refunding active ancestors.
    template <usize LedgerCap, typename Fn>
    auto sweep_revoked(QuotaLedger<LedgerCap> &ledger, Fn &&on_reclaimed) noexcept -> usize {
        usize reclaimed = 0;
        for (u32 i = 0; i < static_cast<u32>(Capacity); ++i) {
            auto const gen = m_generations[i].load(std::memory_order_acquire);
            if ((gen & 1u) == 0u) {
                continue;
            }
            if (!ledger.is_active(m_owners[i])) {
                if (destroy(ledger, EntityId<Tag>{.index = i, .generation = gen}).has_value()) {
                    on_reclaimed(i);
                    ++reclaimed;
                }
            }
        }
        return reclaimed;
    }

    /// Reclaims every live slot backed by a revoked quota node in one contiguous O(N) sweep,
    /// refunding active ancestor pools without recursive destructor chains.
    template <usize LedgerCap>
    auto sweep_revoked(QuotaLedger<LedgerCap> &ledger) noexcept -> usize {
        return sweep_revoked(ledger, [](u32) {});
    }

    /// Visits every currently live entity ID in contiguous slot order.
    template <typename Fn>
    auto for_each_live(Fn &&visit) const noexcept -> void {
        for (u32 i = 0; i < static_cast<u32>(Capacity); ++i) {
            auto const gen = m_generations[i].load(std::memory_order_acquire);
            if ((gen & 1u) != 0u) {
                visit(EntityId<Tag>{.index = i, .generation = gen});
            }
        }
    }

    [[nodiscard]]
    auto live_count() const noexcept -> usize {
        return m_live_count.load(std::memory_order_relaxed);
    }

  private:
    template <typename... InitArgs>
    auto write_columns(u32 const idx, InitArgs &&...args) noexcept -> void {
        (
            [&] {
                std::get<std::array<std::remove_cvref_t<InitArgs>, Capacity>>(m_columns)[idx] =
                    std::forward<InitArgs>(args);
            }(),
            ...);
    }

    auto reset_columns(u32 const idx) noexcept -> void {
        ([&] { std::get<std::array<Components, Capacity>>(m_columns)[idx] = Components{}; }(), ...);
    }

    alignas(64) std::array<std::atomic<u32>, Capacity> m_generations{};
    std::array<QuotaId, Capacity> m_owners{};
    std::tuple<std::array<Components, Capacity>...> m_columns{};
    std::atomic<usize> m_live_count{0};
};
} // namespace ecs_cap

#endif // #ifndef ECS_CAP_SOA_POOL_HPP
