/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef ECS_CAP_QUOTA_POOL_HPP
#define ECS_CAP_QUOTA_POOL_HPP 1

#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <expected>

#include <ecs_cap/entity_id.hpp>

namespace ecs_cap {
/// Hierarchical slot-budget ledger with deterministic O(N) cascading revocation.
///
/// Every kernel resource allocation names a QuotaId in this ledger. Charging walks up the parent
/// chain so a child pool can never exceed either its own ceiling or any ancestor's ceiling.
/// Revoking a node marks that node and every descendant inactive in one pass over the flat SoA
/// arrays, after which object pools and capability tables reclaim all slots backed by inactive
/// nodes in a single contiguous scan.
template <usize MaxPools = 64>
class QuotaLedger final {
  public:
    static_assert(MaxPools > 0 && MaxPools <= 65535);

    constexpr QuotaLedger() = default;

    QuotaLedger(QuotaLedger const &) = delete;
    auto operator=(QuotaLedger const &) -> QuotaLedger & = delete;

    /// Allocates a top-level quota pool that allows up to |limit| live slots.
    [[nodiscard]]
    auto create_root(u32 const limit) noexcept -> std::expected<QuotaId, Err> {
        return allocate_node(NO_PARENT, limit);
    }

    /// Derives a child quota pool bounded by |limit| beneath |parent|.
    [[nodiscard]]
    auto derive(QuotaId const parent, u32 const limit) noexcept -> std::expected<QuotaId, Err> {
        if (!is_active(parent)) {
            return std::unexpected(is_known(parent) ? Err::Revoked : Err::InvalidId);
        }
        return allocate_node(parent.index, limit);
    }

    /// Whether |id| names a live, unrevoked quota pool.
    [[nodiscard]]
    auto is_active(QuotaId const id) const noexcept -> bool {
        if (!is_known(id)) {
            return false;
        }
        return m_active[id.index].load(std::memory_order_acquire);
    }

    /// Current live slot count charged against |id| (including descendants).
    [[nodiscard]]
    auto used(QuotaId const id) const noexcept -> u32 {
        if (!is_known(id)) {
            return 0;
        }
        return m_used[id.index].load(std::memory_order_acquire);
    }

    /// Charges one slot along |id| and all of its ancestors, rolling back partial charges if any
    /// ancestor is revoked or at its limit.
    [[nodiscard]]
    auto try_charge(QuotaId const id) noexcept -> std::expected<void, Err> {
        if (!is_known(id)) {
            return std::unexpected(Err::InvalidId);
        }
        if (!m_active[id.index].load(std::memory_order_acquire)) {
            return std::unexpected(Err::Revoked);
        }

        std::array<u32, MaxPools> charged_chain{};
        usize depth = 0;
        u32 cur = id.index;
        while (cur != NO_PARENT) {
            if (!m_active[cur].load(std::memory_order_acquire)) {
                rollback(charged_chain, depth);
                return std::unexpected(Err::Revoked);
            }
            if (!try_increment_within_limit(cur)) {
                rollback(charged_chain, depth);
                return std::unexpected(Err::QuotaExhausted);
            }
            charged_chain[depth++] = cur;
            cur = m_parents[cur];
        }
        return {};
    }

    /// Refunds one slot along |id| and all of its ancestors. Remains valid even after |id| has
    /// been revoked so that sweeping a revoked child accurately restores its active parent's budget.
    auto refund(QuotaId const id) noexcept -> void {
        if (!is_known(id)) {
            return;
        }
        u32 cur = id.index;
        while (cur != NO_PARENT) {
            m_used[cur].fetch_sub(1u, std::memory_order_acq_rel);
            cur = m_parents[cur];
        }
    }

    /// Marks |id| and all of its descendant quota pools inactive in contiguous array order.
    [[nodiscard]]
    auto revoke(QuotaId const id) noexcept -> std::expected<void, Err> {
        if (!is_known(id)) {
            return std::unexpected(Err::InvalidId);
        }
        m_active[id.index].store(false, std::memory_order_release);

        // Because every derived node is allocated or checked via its parent chain, propagating
        // inactivity until reaching a fixed point over the dense array requires no recursion.
        bool changed = true;
        while (changed) {
            changed = false;
            for (u32 i = 0; i < static_cast<u32>(MaxPools); ++i) {
                if (!m_active[i].load(std::memory_order_relaxed)) {
                    continue;
                }
                auto const p = m_parents[i];
                if (p != NO_PARENT && !m_active[p].load(std::memory_order_acquire)) {
                    m_active[i].store(false, std::memory_order_release);
                    changed = true;
                }
            }
        }
        return {};
    }

    /// Recycles revoked quota slots whose live charge count has drained to zero, advancing their
    /// generation to even so stale QuotaIds remain invalid while slots can be reused.
    auto reclaim_inactive() noexcept -> usize {
        usize reclaimed = 0;
        for (u32 i = 0; i < static_cast<u32>(MaxPools); ++i) {
            auto gen = m_generations[i].load(std::memory_order_acquire);
            if ((gen & 1u) == 0u) {
                continue;
            }
            if (!m_active[i].load(std::memory_order_acquire) &&
                m_used[i].load(std::memory_order_acquire) == 0u) {
                m_parents[i] = NO_PARENT;
                m_limits[i] = 0u;
                if (m_generations[i].compare_exchange_strong(
                        gen, gen + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    ++reclaimed;
                }
            }
        }
        return reclaimed;
    }

  private:
    static constexpr u32 NO_PARENT = 0xFFFF'FFFFu;

    [[nodiscard]]
    auto is_known(QuotaId const id) const noexcept -> bool {
        return id.alive() && id.index < MaxPools &&
               m_generations[id.index].load(std::memory_order_acquire) == id.generation;
    }

    [[nodiscard]]
    auto allocate_node(u32 const parent, u32 const limit) noexcept -> std::expected<QuotaId, Err> {
        for (u32 i = 0; i < static_cast<u32>(MaxPools); ++i) {
            auto gen = m_generations[i].load(std::memory_order_relaxed);
            if ((gen & 1u) != 0u) {
                continue;
            }
            if (m_generations[i].compare_exchange_strong(gen, gen + 1u, std::memory_order_acq_rel,
                                                         std::memory_order_relaxed)) {
                m_parents[i] = parent;
                m_limits[i] = limit;
                m_used[i].store(0u, std::memory_order_relaxed);
                m_active[i].store(true, std::memory_order_release);
                return QuotaId{.index = i, .generation = gen + 1u};
            }
        }
        return std::unexpected(Err::PoolFull);
    }

    [[nodiscard]]
    auto try_increment_within_limit(u32 const node) noexcept -> bool {
        auto const limit = m_limits[node];
        auto cur = m_used[node].load(std::memory_order_relaxed);
        while (cur < limit) {
            if (m_used[node].compare_exchange_weak(cur, cur + 1u, std::memory_order_acq_rel,
                                                   std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    auto rollback(std::array<u32, MaxPools> const &chain, usize const depth) noexcept -> void {
        for (usize i = 0; i < depth; ++i) {
            m_used[chain[i]].fetch_sub(1u, std::memory_order_acq_rel);
        }
    }

    alignas(64) std::array<std::atomic<u32>, MaxPools> m_generations{};
    std::array<std::atomic<bool>, MaxPools> m_active{};
    std::array<std::atomic<u32>, MaxPools> m_used{};
    std::array<u32, MaxPools> m_limits{};
    std::array<u32, MaxPools> m_parents{};
};
} // namespace ecs_cap

#endif // #ifndef ECS_CAP_QUOTA_POOL_HPP
