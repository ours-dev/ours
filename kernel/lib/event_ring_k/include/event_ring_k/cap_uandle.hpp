/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_K_CAP_UANDLE_HPP
#define EVENT_RING_K_CAP_UANDLE_HPP 1

#include <ours/rights.hpp>
#include <ours/types.hpp>

#include <utility>

#include <ecs_cap/capability.hpp>

namespace ours::event_ring_k {
/// Kernel-private 2-bit low-tag partition of 32-bit `ours::Uandle`:
/// - `0b00`: `Uandle::Invalid` (and unaligned zero-tag values).
/// - `0b01`: `DomainCapSpace` capability (`12-bit slot [0..4095]` at bits `2..13`,
///           `18-bit gen_half` at bits `14..31` encoding odd 19-bit generation `(gen_half << 1) | 1`).
/// - `0b10`: One-shot `Reply` handle (`12-bit packed = (ring_index << 6) | (reply_slot & 0x3F)`
///           at bits `2..13`, `18-bit gen_half` at bits `14..31` encoding odd 19-bit generation).
/// - `0b11`: Kernel `HandleTable` object handle (`HANDLE_FIXED_BITS_MASK == 0x3`).
inline constexpr u32 UANDLE_TAG_MASK = 0x3u;
inline constexpr u32 UANDLE_TAG_INVALID = 0x0u;
inline constexpr u32 UANDLE_TAG_CAP = 0x1u;
inline constexpr u32 UANDLE_TAG_REPLY = 0x2u;
inline constexpr u32 UANDLE_TAG_OBJECT = 0x3u;

inline constexpr u32 CAP_SLOT_INDEX_LIMIT = 4096u;
inline constexpr u32 CAP_GENERATION_MASK = 0x7'FFFFu;

[[nodiscard]]
constexpr auto is_cap_uandle(ours::Uandle const h) noexcept -> bool {
    return (std::to_underlying(h) & UANDLE_TAG_MASK) == UANDLE_TAG_CAP;
}

[[nodiscard]]
constexpr auto is_reply_uandle(ours::Uandle const h) noexcept -> bool {
    return (std::to_underlying(h) & UANDLE_TAG_MASK) == UANDLE_TAG_REPLY;
}

[[nodiscard]]
constexpr auto is_object_uandle(ours::Uandle const h) noexcept -> bool {
    return (std::to_underlying(h) & UANDLE_TAG_MASK) == UANDLE_TAG_OBJECT;
}

[[nodiscard]]
constexpr auto slot_to_cap_uandle(ecs_cap::CapSlotId const slot) noexcept -> ours::Uandle {
    if (!slot.alive() || slot.index >= CAP_SLOT_INDEX_LIMIT) {
        return ours::Uandle::Invalid;
    }
    auto const gen_half = (slot.generation & CAP_GENERATION_MASK) >> 1u;
    return static_cast<ours::Uandle>(UANDLE_TAG_CAP | ((slot.index & 0xFFFu) << 2u) |
                                     (gen_half << 14u));
}

[[nodiscard]]
constexpr auto cap_uandle_to_slot(ours::Uandle const h) noexcept -> ecs_cap::CapSlotId {
    if (!is_cap_uandle(h)) {
        return ecs_cap::CapSlotId{};
    }
    auto const raw = std::to_underlying(h);
    return ecs_cap::CapSlotId{
        .index = (raw >> 2u) & 0xFFFu,
        .generation = ((raw >> 14u) << 1u) | 1u,
    };
}

[[nodiscard]]
constexpr auto pack_reply_uandle(u32 const ring_index, u32 const reply_slot,
                                 u32 const odd_generation) noexcept -> ours::Uandle {
    if (ring_index >= 64u || reply_slot >= 64u || (odd_generation & 1u) == 0u) {
        return ours::Uandle::Invalid;
    }
    auto const packed12 = ((ring_index & 0x3Fu) << 6u) | (reply_slot & 0x3Fu);
    auto const gen_half = (odd_generation & CAP_GENERATION_MASK) >> 1u;
    return static_cast<ours::Uandle>(UANDLE_TAG_REPLY | (packed12 << 2u) | (gen_half << 14u));
}

[[nodiscard]]
constexpr auto unpack_reply_uandle(ours::Uandle const h, u32 *const ring_index_out,
                                   u32 *const reply_slot_out, u32 *const odd_gen_out) noexcept
    -> bool {
    if (!is_reply_uandle(h)) {
        return false;
    }
    auto const raw = std::to_underlying(h);
    auto const packed12 = (raw >> 2u) & 0xFFFu;
    *ring_index_out = packed12 >> 6u;
    *reply_slot_out = packed12 & 0x3Fu;
    *odd_gen_out = ((raw >> 14u) << 1u) | 1u;
    return true;
}

/// Valid `ours::Rights` bits recognized on capability-backed `0b01` `Uandle`s.
inline constexpr Rights VALID_CAP_USER_RIGHTS = Rights::Duplicate | Rights::Transfer |
                                                Rights::Read | Rights::Write | Rights::Execute |
                                                Rights::Destroy | Rights::Mint;

inline constexpr ecs_cap::Rights ALL_ECS_RIGHTS =
    ecs_cap::Rights::Read | ecs_cap::Rights::Write | ecs_cap::Rights::Execute |
    ecs_cap::Rights::Send | ecs_cap::Rights::Receive | ecs_cap::Rights::Grant |
    ecs_cap::Rights::Mint | ecs_cap::Rights::Manage | ecs_cap::Rights::Duplicate;

inline constexpr ecs_cap::Rights FRAME_ECS_RIGHTS_MASK =
    ecs_cap::Rights::Read | ecs_cap::Rights::Write | ecs_cap::Rights::Execute |
    ecs_cap::Rights::Grant | ecs_cap::Rights::Manage | ecs_cap::Rights::Duplicate;

inline constexpr ecs_cap::Rights IPC_ECS_RIGHTS_MASK =
    ecs_cap::Rights::Send | ecs_cap::Rights::Receive | ecs_cap::Rights::Grant |
    ecs_cap::Rights::Mint | ecs_cap::Rights::Manage | ecs_cap::Rights::Duplicate;

[[nodiscard]]
constexpr auto has_unknown_cap_user_rights(Rights const rights) noexcept -> bool {
    if (rights == Rights::SameRights) {
        return false;
    }
    return (std::to_underlying(rights) & ~std::to_underlying(VALID_CAP_USER_RIGHTS)) != 0u;
}

[[nodiscard]]
constexpr auto user_rights_to_ecs(Rights const rights) noexcept -> ecs_cap::Rights {
    if (rights == Rights::SameRights) {
        return ALL_ECS_RIGHTS;
    }
    ecs_cap::Rights out = ecs_cap::Rights::None;
    if (!!(rights & Rights::Read)) {
        out = out | ecs_cap::Rights::Read | ecs_cap::Rights::Receive;
    }
    if (!!(rights & Rights::Write)) {
        out = out | ecs_cap::Rights::Write | ecs_cap::Rights::Send;
    }
    if (!!(rights & Rights::Execute)) {
        out = out | ecs_cap::Rights::Execute;
    }
    if (!!(rights & Rights::Transfer)) {
        out = out | ecs_cap::Rights::Grant;
    }
    if (!!(rights & Rights::Duplicate)) {
        out = out | ecs_cap::Rights::Duplicate;
    }
    if (!!(rights & Rights::Destroy)) {
        out = out | ecs_cap::Rights::Manage;
    }
    if (!!(rights & Rights::Mint)) {
        out = out | ecs_cap::Rights::Mint;
    }
    return out;
}

[[nodiscard]]
constexpr auto user_rights_to_ecs_for_kind(ecs_cap::PrimitiveKind const kind,
                                           Rights const rights) noexcept -> ecs_cap::Rights {
    auto const mapped = user_rights_to_ecs(rights);
    return kind == ecs_cap::PrimitiveKind::FrameObject ? (mapped & FRAME_ECS_RIGHTS_MASK)
                                                       : (mapped & IPC_ECS_RIGHTS_MASK);
}

[[nodiscard]]
constexpr auto ecs_to_user_rights(ecs_cap::Rights const rights) noexcept -> Rights {
    Rights out = Rights::None;
    if (ecs_cap::has_all(rights, ecs_cap::Rights::Read) ||
        ecs_cap::has_all(rights, ecs_cap::Rights::Receive)) {
        out |= Rights::Read;
    }
    if (ecs_cap::has_all(rights, ecs_cap::Rights::Write) ||
        ecs_cap::has_all(rights, ecs_cap::Rights::Send)) {
        out |= Rights::Write;
    }
    if (ecs_cap::has_all(rights, ecs_cap::Rights::Execute)) {
        out |= Rights::Execute;
    }
    if (ecs_cap::has_all(rights, ecs_cap::Rights::Grant)) {
        out |= Rights::Transfer;
    }
    if (ecs_cap::has_all(rights, ecs_cap::Rights::Duplicate)) {
        out |= Rights::Duplicate;
    }
    if (ecs_cap::has_all(rights, ecs_cap::Rights::Manage)) {
        out |= Rights::Destroy;
    }
    if (ecs_cap::has_all(rights, ecs_cap::Rights::Mint)) {
        out |= Rights::Mint;
    }
    return out;
}
} // namespace ours::event_ring_k

#endif // #ifndef EVENT_RING_K_CAP_UANDLE_HPP
