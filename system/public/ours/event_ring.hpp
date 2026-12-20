/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_EVENT_RING_HPP
#define OURS_EVENT_RING_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <utility>

#include <ustl/util/enum_bits.hpp>

namespace ours {
/// Generational capability token naming an entry in the calling domain's capability table.
///
/// Encodes the 32-bit slot index in the low half and the 32-bit odd liveness generation in the
/// high half. Zero never names a live capability because active slot generations are always odd.
enum class CapToken : u64 {
    Invalid = 0,
};

[[nodiscard]]
constexpr auto pack_cap_token(u32 const index, u32 const generation) noexcept -> CapToken {
    return static_cast<CapToken>((static_cast<u64>(generation) << 32) | static_cast<u64>(index));
}

[[nodiscard]]
constexpr auto cap_token_index(CapToken const token) noexcept -> u32 {
    return static_cast<u32>(std::to_underlying(token) & 0xFFFF'FFFFull);
}

[[nodiscard]]
constexpr auto cap_token_generation(CapToken const token) noexcept -> u32 {
    return static_cast<u32>(std::to_underlying(token) >> 32);
}

/// Authority mask carried on an ECS capability value across the system-call ABI.
enum class CapRights : u32 {
    None = 0,
    Read = 1u << 0,
    Write = 1u << 1,
    Execute = 1u << 2,
    Send = 1u << 3,
    Receive = 1u << 4,
    Grant = 1u << 5,
    Mint = 1u << 6,
    Manage = 1u << 7,
};
USTL_ENABLE_ENUM_BITMASK(CapRights);

/// Options accepted by ring_create.
enum class RingCreateOptions : u32 {
    None = 0,
};

/// Options accepted by ring_enter.
enum class RingEnterOptions : u32 {
    None = 0,
    /// Blocks interruptibly after draining submissions until at least one completion entry is
    /// ready on the ring's completion queue or the ring is torn down.
    Wait = 1u << 0,
};
USTL_ENABLE_ENUM_BITMASK(RingEnterOptions);

/// Default descriptor count per submission and completion ring inside one shared EventRing page.
inline constexpr usize EVENT_RING_CAPACITY = 16;

/// Size in bytes of the pinned shared VMO backing one EventRing.
inline constexpr usize EVENT_RING_VMO_BYTES = 4096;

/// Auxiliary selector passed to `cap_import(Uandle::Invalid, HW_TOKEN_VIRTUAL, ...)` to mint an
/// `HwToken` capability backed by a virtual interrupt source triggered via SQEs.
inline constexpr u64 HW_TOKEN_VIRTUAL = 0xFFFF'FFFF'FFFF'FFFFull;

// Generated vDSO entry declarations from //system/public/ours/syscalls/event_ring.gni.
#include <ours/vdso_decls/event_ring.inc>
} // namespace ours

#endif // #ifndef OURS_EVENT_RING_HPP
