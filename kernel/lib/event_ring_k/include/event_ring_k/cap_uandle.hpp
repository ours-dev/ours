/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_K_CAP_UANDLE_HPP
#define EVENT_RING_K_CAP_UANDLE_HPP 1

#include <ours/types.hpp>

#include <utility>

namespace ours::event_ring_k {
/// Kernel-private 2-bit low-tag partition of 32-bit `ours::Uandle`:
/// - `0b00`: `Uandle::Invalid` (and unaligned zero-tag values).
/// - `0b10`: One-shot `Reply` handle (`12-bit packed = (ring_index << 6) | (reply_slot & 0x3F)`
///           at bits `2..13`, `18-bit gen_half` at bits `14..31` encoding odd 19-bit generation).
/// - `0b11`: Kernel `HandleTable` object handle (`HANDLE_FIXED_BITS_MASK == 0x3`).
inline constexpr u32 UANDLE_TAG_MASK = 0x3u;
inline constexpr u32 UANDLE_TAG_INVALID = 0x0u;
inline constexpr u32 UANDLE_TAG_REPLY = 0x2u;
inline constexpr u32 UANDLE_TAG_OBJECT = 0x3u;

inline constexpr u32 REPLY_GENERATION_MASK = 0x7'FFFFu;

[[nodiscard]]
constexpr auto is_reply_uandle(ours::Uandle const h) noexcept -> bool {
    return (std::to_underlying(h) & UANDLE_TAG_MASK) == UANDLE_TAG_REPLY;
}

[[nodiscard]]
constexpr auto is_object_uandle(ours::Uandle const h) noexcept -> bool {
    return (std::to_underlying(h) & UANDLE_TAG_MASK) == UANDLE_TAG_OBJECT;
}

[[nodiscard]]
constexpr auto pack_reply_uandle(u32 const ring_index, u32 const reply_slot,
                                 u32 const odd_generation) noexcept -> ours::Uandle {
    if (ring_index >= 64u || reply_slot >= 64u || (odd_generation & 1u) == 0u) {
        return ours::Uandle::Invalid;
    }
    auto const packed12 = ((ring_index & 0x3Fu) << 6u) | (reply_slot & 0x3Fu);
    auto const gen_half = (odd_generation & REPLY_GENERATION_MASK) >> 1u;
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
} // namespace ours::event_ring_k

#endif // #ifndef EVENT_RING_K_CAP_UANDLE_HPP
