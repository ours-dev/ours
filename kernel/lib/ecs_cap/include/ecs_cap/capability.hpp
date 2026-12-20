/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef ECS_CAP_CAPABILITY_HPP
#define ECS_CAP_CAPABILITY_HPP 1

#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <expected>

#include <ecs_cap/entity_id.hpp>
#include <ecs_cap/quota_pool.hpp>

namespace ecs_cap {
/// Orthogonal primitive kinds managed by the kernel capability model.
enum class PrimitiveKind : u8 {
    None = 0,
    QuotaPool = 1,
    CapTable = 2,
    FrameObject = 3,
    AddressSpace = 4,
    EventRing = 5,
    Sandbox = 6,
    ExecCtx = 7,
    HwToken = 8,
};

/// Fine-grained authority bits carried on a capability value.
enum class Rights : u16 {
    None = 0,
    Read = 1u << 0,
    Write = 1u << 1,
    Execute = 1u << 2,
    Send = 1u << 3,
    Receive = 1u << 4,
    Grant = 1u << 5,
    /// Permits stamping a non-zero sender |badge| onto an unbadged capability. Automatically
    /// stripped once a badge is stamped so recipients can never alter or forge sender identity.
    Mint = 1u << 6,
    Manage = 1u << 7,
};

[[nodiscard]]
constexpr auto operator|(Rights const lhs, Rights const rhs) noexcept -> Rights {
    return static_cast<Rights>(static_cast<u16>(lhs) | static_cast<u16>(rhs));
}

[[nodiscard]]
constexpr auto operator&(Rights const lhs, Rights const rhs) noexcept -> Rights {
    return static_cast<Rights>(static_cast<u16>(lhs) & static_cast<u16>(rhs));
}

[[nodiscard]]
constexpr auto has_all(Rights const held, Rights const required) noexcept -> bool {
    return (held & required) == required;
}

/// 32-byte value capability naming a kernel entity, its backing quota pool, its permitted rights,
/// and an optional kernel-stamped sender badge.
struct alignas(32) Capability {
    PrimitiveKind kind = PrimitiveKind::None;
    u8 flags = 0;
    Rights rights = Rights::None;
    u32 entity_index = 0;
    u32 entity_generation = 0;
    QuotaId quota{};
    u32 reserved = 0;
    u64 badge = 0;

    [[nodiscard]]
    static constexpr auto make(PrimitiveKind const kind, Rights const rights,
                               u32 const entity_index, u32 const entity_generation,
                               QuotaId const quota, u64 const badge = 0) noexcept -> Capability {
        return Capability{
            .kind = kind,
            .flags = 0,
            .rights = rights,
            .entity_index = entity_index,
            .entity_generation = entity_generation,
            .quota = quota,
            .reserved = 0,
            .badge = badge,
        };
    }

    /// Derives a capability with monotonically reduced rights and an optional one-way |new_badge|.
    [[nodiscard]]
    constexpr auto attenuate(Rights const mask, u64 const new_badge) const noexcept
        -> std::expected<Capability, Err> {
        auto next_rights = rights & mask;
        u64 final_badge = badge;
        if (new_badge != 0) {
            if (!has_all(rights, Rights::Mint) || badge != 0) {
                return std::unexpected(Err::AccessDenied);
            }
            final_badge = new_badge;
            next_rights = static_cast<Rights>(static_cast<u16>(next_rights) &
                                              static_cast<u16>(~static_cast<u16>(Rights::Mint)));
        }
        return Capability{
            .kind = kind,
            .flags = flags,
            .rights = next_rights,
            .entity_index = entity_index,
            .entity_generation = entity_generation,
            .quota = quota,
            .reserved = 0,
            .badge = final_badge,
        };
    }

    constexpr auto operator==(Capability const &) const noexcept -> bool = default;
};
static_assert(sizeof(Capability) == 32);

struct CapSlotTag {};

/// Generational index into a sandbox's CapTable.
using CapSlotId = EntityId<CapSlotTag>;

/// Flat, pointer-free capability table for a sandbox domain.
template <usize Capacity = 256>
class CapTable final {
  public:
    static_assert(Capacity > 0 && Capacity <= 0xFFFF'FFFFull);

    constexpr CapTable() = default;

    CapTable(CapTable const &) = delete;
    auto operator=(CapTable const &) -> CapTable & = delete;

    [[nodiscard]]
    auto insert(Capability const &cap) noexcept -> std::expected<CapSlotId, Err> {
        if (cap.kind == PrimitiveKind::None) {
            return std::unexpected(Err::InvalidCap);
        }
        for (u32 i = 0; i < static_cast<u32>(Capacity); ++i) {
            auto gen = m_generations[i].load(std::memory_order_relaxed);
            if ((gen & 1u) != 0u) {
                continue;
            }
            if (m_generations[i].compare_exchange_strong(gen, gen + 1u, std::memory_order_acq_rel,
                                                         std::memory_order_relaxed)) {
                m_caps[i] = cap;
                m_live_count.fetch_add(1u, std::memory_order_relaxed);
                return CapSlotId{.index = i, .generation = gen + 1u};
            }
        }
        return std::unexpected(Err::PoolFull);
    }

    /// Resolves |slot| and verifies that it holds every right in |required|.
    [[nodiscard]]
    auto resolve(CapSlotId const slot, Rights const required) const noexcept
        -> std::expected<Capability, Err> {
        if (!slot.alive() || slot.index >= Capacity) {
            return std::unexpected(Err::InvalidCap);
        }
        if (m_generations[slot.index].load(std::memory_order_acquire) != slot.generation) {
            return std::unexpected(Err::InvalidCap);
        }
        auto const cap = m_caps[slot.index];
        if (!has_all(cap.rights, required)) {
            return std::unexpected(Err::AccessDenied);
        }
        if (m_generations[slot.index].load(std::memory_order_acquire) != slot.generation) {
            return std::unexpected(Err::InvalidCap);
        }
        return cap;
    }

    [[nodiscard]]
    auto remove(CapSlotId const slot) noexcept -> std::expected<Capability, Err> {
        if (!slot.alive() || slot.index >= Capacity) {
            return std::unexpected(Err::InvalidCap);
        }
        auto expected = slot.generation;
        if (!m_generations[slot.index].compare_exchange_strong(
                expected, expected + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return std::unexpected(Err::InvalidCap);
        }
        auto const removed = m_caps[slot.index];
        m_caps[slot.index] = Capability{};
        m_live_count.fetch_sub(1u, std::memory_order_relaxed);
        return removed;
    }

    /// Removes every capability whose backing quota node is no longer active in |ledger|.
    template <usize LedgerCap>
    auto sweep_revoked(QuotaLedger<LedgerCap> const &ledger) noexcept -> usize {
        usize swept = 0;
        for (u32 i = 0; i < static_cast<u32>(Capacity); ++i) {
            auto const gen = m_generations[i].load(std::memory_order_acquire);
            if ((gen & 1u) == 0u) {
                continue;
            }
            if (!ledger.is_active(m_caps[i].quota)) {
                if (remove(CapSlotId{.index = i, .generation = gen}).has_value()) {
                    ++swept;
                }
            }
        }
        return swept;
    }

    [[nodiscard]]
    auto live_count() const noexcept -> usize {
        return m_live_count.load(std::memory_order_relaxed);
    }

  private:
    alignas(64) std::array<std::atomic<u32>, Capacity> m_generations{};
    std::array<Capability, Capacity> m_caps{};
    std::atomic<usize> m_live_count{0};
};
} // namespace ecs_cap

#endif // #ifndef ECS_CAP_CAPABILITY_HPP
