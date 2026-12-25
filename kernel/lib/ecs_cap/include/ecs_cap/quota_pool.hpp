/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef ECS_CAP_QUOTA_POOL_HPP
#define ECS_CAP_QUOTA_POOL_HPP 1

#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <expected>

#include <ecs_cap/entity_id.hpp>

namespace ecs_cap {
/// Hierarchical slot-budget ledger with O(1) bitmask node allocation, O(1) leaf-session
/// revocation, and bitmask-accelerated cascading tree revocation.
///
/// Every kernel resource allocation names a QuotaId in this ledger. Charging walks up the parent
/// chain so a child pool can never exceed either its own ceiling or any ancestor's ceiling.
/// Leaf quota pools (`m_children[idx] == 0`) revoke and recycle in O(1); interior pools with
/// derived children cascade inactivity across only live occupied bits in `m_live_mask`.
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

    /// Whether |id| currently has any unreclaimed child quota nodes derived beneath it.
    [[nodiscard]]
    auto has_children(QuotaId const id) const noexcept -> bool {
        if (!is_known(id)) {
            return false;
        }
        return m_children[id.index].load(std::memory_order_acquire) != 0u;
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

    /// Marks |id| and all of its descendant quota pools inactive. Strictly O(1) when |id| is a
    /// leaf quota pool (`m_children[id.index] == 0`).
    [[nodiscard]]
    auto revoke(QuotaId const id) noexcept -> std::expected<void, Err> {
        if (!is_known(id)) {
            return std::unexpected(Err::InvalidId);
        }
        m_active[id.index].store(false, std::memory_order_release);
        if (m_children[id.index].load(std::memory_order_acquire) == 0u) {
            return {};
        }

        // Propagate inactivity across only live occupied bits in m_live_mask.
        bool changed = true;
        while (changed) {
            changed = false;
            for (usize w = 0; w < WORDS; ++w) {
                u64 bits = m_live_mask[w].load(std::memory_order_acquire);
                while (bits != 0u) {
                    auto const bit = static_cast<u32>(std::countr_zero(bits));
                    bits &= (bits - 1u);
                    auto const i = static_cast<u32>(w * 64u) + bit;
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
        }
        return {};
    }

    /// Immediately recycles a single revoked leaf quota node whose charge count and child count
    /// are both zero in O(1), advancing its generation to even so stale QuotaIds stay invalid.
    auto try_reclaim_leaf(QuotaId const id) noexcept -> bool {
        if (!is_known(id)) {
            return false;
        }
        auto const i = id.index;
        if (m_active[i].load(std::memory_order_acquire) ||
            m_used[i].load(std::memory_order_acquire) != 0u ||
            m_children[i].load(std::memory_order_acquire) != 0u) {
            return false;
        }
        return retire_slot(i, id.generation);
    }

    /// Recycles all revoked quota slots whose live charge counts and child counts have drained to
    /// zero, visiting only live bits in `m_live_mask`.
    auto reclaim_inactive() noexcept -> usize {
        usize reclaimed = 0;
        bool progress = true;
        while (progress) {
            progress = false;
            for (usize w = 0; w < WORDS; ++w) {
                u64 bits = m_live_mask[w].load(std::memory_order_acquire);
                while (bits != 0u) {
                    auto const bit = static_cast<u32>(std::countr_zero(bits));
                    bits &= (bits - 1u);
                    auto const i = static_cast<u32>(w * 64u) + bit;
                    auto const gen = m_generations[i].load(std::memory_order_acquire);
                    if ((gen & 1u) == 0u) {
                        continue;
                    }
                    if (!m_active[i].load(std::memory_order_acquire) &&
                        m_used[i].load(std::memory_order_acquire) == 0u &&
                        m_children[i].load(std::memory_order_acquire) == 0u) {
                        if (retire_slot(i, gen)) {
                            ++reclaimed;
                            progress = true;
                        }
                    }
                }
            }
        }
        return reclaimed;
    }

  private:
    static constexpr u32 NO_PARENT = 0xFFFF'FFFFu;
    static constexpr usize WORDS = (MaxPools + 63u) / 64u;

    [[nodiscard]]
    static constexpr auto word_valid_mask(usize const w) noexcept -> u64 {
        auto const rem = MaxPools - w * 64u;
        return rem >= 64u ? ~u64{0} : ((u64{1} << rem) - 1u);
    }

    [[nodiscard]]
    auto is_known(QuotaId const id) const noexcept -> bool {
        return id.alive() && id.index < MaxPools &&
               m_generations[id.index].load(std::memory_order_acquire) == id.generation;
    }

    auto retire_slot(u32 const i, u32 expected_gen) noexcept -> bool {
        auto const parent = m_parents[i];
        if (!m_generations[i].compare_exchange_strong(expected_gen, expected_gen + 1u,
                                                      std::memory_order_acq_rel,
                                                      std::memory_order_relaxed)) {
            return false;
        }
        m_parents[i] = NO_PARENT;
        m_limits[i] = 0u;
        if (parent != NO_PARENT) {
            m_children[parent].fetch_sub(1u, std::memory_order_acq_rel);
        }
        m_live_mask[i >> 6u].fetch_and(~(u64{1} << (i & 63u)), std::memory_order_release);
        return true;
    }

    [[nodiscard]]
    auto allocate_node(u32 const parent, u32 const limit) noexcept -> std::expected<QuotaId, Err> {
        for (usize w = 0; w < WORDS; ++w) {
            auto const valid = word_valid_mask(w);
            u64 free_bits = (~m_live_mask[w].load(std::memory_order_relaxed)) & valid;
            while (free_bits != 0u) {
                auto const bit = static_cast<u32>(std::countr_zero(free_bits));
                auto const i = static_cast<u32>(w * 64u) + bit;
                auto gen = m_generations[i].load(std::memory_order_relaxed);
                if ((gen & 1u) != 0u) {
                    free_bits &= (free_bits - 1u);
                    continue;
                }
                if (m_generations[i].compare_exchange_strong(
                        gen, gen + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    m_parents[i] = parent;
                    m_limits[i] = limit;
                    m_used[i].store(0u, std::memory_order_relaxed);
                    m_children[i].store(0u, std::memory_order_relaxed);
                    if (parent != NO_PARENT) {
                        m_children[parent].fetch_add(1u, std::memory_order_acq_rel);
                    }
                    m_active[i].store(true, std::memory_order_release);
                    m_live_mask[w].fetch_or(u64{1} << bit, std::memory_order_release);
                    return QuotaId{.index = i, .generation = gen + 1u};
                }
                free_bits = (~m_live_mask[w].load(std::memory_order_relaxed)) & valid;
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

    alignas(64) std::array<std::atomic<u64>, WORDS> m_live_mask{};
    alignas(64) std::array<std::atomic<u32>, MaxPools> m_generations{};
    std::array<std::atomic<bool>, MaxPools> m_active{};
    std::array<std::atomic<u32>, MaxPools> m_used{};
    std::array<std::atomic<u32>, MaxPools> m_children{};
    std::array<u32, MaxPools> m_limits{};
    std::array<u32, MaxPools> m_parents{};
};
} // namespace ecs_cap

#endif // #ifndef ECS_CAP_QUOTA_POOL_HPP
