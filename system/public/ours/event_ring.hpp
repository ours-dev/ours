/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_EVENT_RING_HPP
#define OURS_EVENT_RING_HPP 1

#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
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

/// Low two-bit tag space partitioning 32-bit `Uandle` values without ambiguity:
/// - `0b00`: `Uandle::Invalid` (`0`)
/// - `0b11`: Kernel `HandleTable` object handles (`Vmo`, `Vma`, `Process`, `Thread`, `Job`,
///           `Resource`, `Iommu`, `Bti`, `Pmt`, `Sampler`, legacy `Channel`/`Port`/`Interrupt`)
/// - `0b01`: `DomainCapSpace` capability handles (`Session`, `EventRing`, `Endpoint`, `HwToken`,
///           `TimerToken`, `SignalToken`, `FrameObject`)
inline constexpr u32 CAP_UANDLE_MASK = 0x3u;
inline constexpr u32 CAP_UANDLE_TAG = 0x1u;
inline constexpr u32 CAP_UANDLE_SLOT_SHIFT = 2u;
inline constexpr u32 CAP_UANDLE_SLOT_MASK = 0xFFFu;
inline constexpr u32 CAP_UANDLE_GEN_SHIFT = 14u;
inline constexpr u32 CAP_UANDLE_GEN_HALF_MASK = 0x3'FFFFu;

/// True when |handle| carries the disjoint `0b01` capability-table tag.
[[nodiscard]]
constexpr auto is_cap_uandle(Uandle const handle) noexcept -> bool {
    return (std::to_underlying(handle) & CAP_UANDLE_MASK) == CAP_UANDLE_TAG;
}

/// Packs a live 64-bit `CapToken` (`index < 4096`, odd 19-bit `generation`) losslessly into a
/// 32-bit `0b01`-tagged `Uandle` suitable for `wire::Message::handles` and `process_start`.
[[nodiscard]]
constexpr auto cap_to_uandle(CapToken const token) noexcept -> Uandle {
    if (token == CapToken::Invalid) {
        return Uandle::Invalid;
    }
    auto const index = cap_token_index(token);
    auto const gen = cap_token_generation(token);
    if (index > CAP_UANDLE_SLOT_MASK || (gen & 1u) == 0u) {
        return Uandle::Invalid;
    }
    auto const raw = (((gen >> 1u) & CAP_UANDLE_GEN_HALF_MASK) << CAP_UANDLE_GEN_SHIFT) |
                     ((index & CAP_UANDLE_SLOT_MASK) << CAP_UANDLE_SLOT_SHIFT) | CAP_UANDLE_TAG;
    return static_cast<Uandle>(raw);
}

/// Unpacks a `0b01`-tagged `Uandle` back into its lossless 64-bit `CapToken`, or returns
/// `CapToken::Invalid` if |handle| does not carry `CAP_UANDLE_TAG`.
[[nodiscard]]
constexpr auto uandle_to_cap(Uandle const handle) noexcept -> CapToken {
    if (!is_cap_uandle(handle)) {
        return CapToken::Invalid;
    }
    auto const raw = std::to_underlying(handle);
    auto const index = (raw >> CAP_UANDLE_SLOT_SHIFT) & CAP_UANDLE_SLOT_MASK;
    auto const gen = (((raw >> CAP_UANDLE_GEN_SHIFT) & CAP_UANDLE_GEN_HALF_MASK) << 1u) | 1u;
    return pack_cap_token(index, gen);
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

/// Default authority granted on newly created entangled `Session` endpoints.
inline constexpr CapRights SESSION_DEFAULT_RIGHTS =
    CapRights::Send | CapRights::Receive | CapRights::Grant | CapRights::Manage;

/// Options accepted by endpoint_create.
enum class EndpointCreateOptions : u32 {
    None = 0,
};
USTL_ENABLE_ENUM_BITMASK(EndpointCreateOptions);

/// Options accepted by ring_create.
///
/// Low three bits select the power-of-two submission/completion descriptor capacity (`None` = 16,
/// `Cap32` = 32, `Cap64` = 64, `Cap128` = 128, `Cap256` = 256).
enum class RingCreateOptions : u32 {
    None = 0,
    Cap32 = 1u,
    Cap64 = 2u,
    Cap128 = 3u,
    Cap256 = 4u,
    CapacityMask = 0x7u,
};
USTL_ENABLE_ENUM_BITMASK(RingCreateOptions);

/// Options accepted by ring_enter.
enum class RingEnterOptions : u32 {
    None = 0,
    /// Blocks interruptibly after draining submissions until at least one completion entry is
    /// ready on the ring's completion queue, |deadline| expires, or the ring is torn down.
    Wait = 1u << 0,
    /// Blocks interruptibly until destination completion queues expose enough unreserved credits to
    /// accept every submitted entry in the batch (up to |deadline|), keeping unaccepted entries in
    /// place at the submission head rather than returning immediately on backpressure.
    WaitSend = 1u << 1,
};
USTL_ENABLE_ENUM_BITMASK(RingEnterOptions);

/// Options accepted by session_create.
enum class SessionCreateOptions : u32 {
    None = 0,
};
USTL_ENABLE_ENUM_BITMASK(SessionCreateOptions);

/// Options accepted by session_write.
enum class SessionWriteOptions : u32 {
    None = 0,
};
USTL_ENABLE_ENUM_BITMASK(SessionWriteOptions);

/// Options accepted by session_read.
enum class SessionReadOptions : u32 {
    None = 0,
    /// Blocks interruptibly up to |deadline| until a message is queued or the peer closes.
    Wait = 1u << 0,
    /// Drops a front message that exceeds |num_bytes| or |num_handles| while still reporting
    /// `Status::BufferTooSmall` and its sizes.
    Discard = 1u << 1,
};
USTL_ENABLE_ENUM_BITMASK(SessionReadOptions);

/// Options accepted by session_call.
enum class SessionCallOptions : u32 {
    None = 0,
};
USTL_ENABLE_ENUM_BITMASK(SessionCallOptions);

/// Maximum byte payload and mixed handle/capability array lengths per `Session` message.
inline constexpr u32 SESSION_MAX_MSG_BYTES = 4096;
inline constexpr u32 SESSION_MAX_MSG_HANDLES = 64;

/// Request and reply buffers passed to 1-syscall `session_call`.
struct SessionCallArgs {
    void const *wr_bytes = nullptr;
    Uandle const *wr_handles = nullptr;
    void *rd_bytes = nullptr;
    Uandle *rd_handles = nullptr;
    u32 wr_num_bytes = 0;
    u32 wr_num_handles = 0;
    u32 rd_num_bytes = 0;
    u32 rd_num_handles = 0;
};
static_assert(sizeof(SessionCallArgs) == 48);

/// Default descriptor count per submission and completion ring inside a 1-page EventRing.
inline constexpr usize EVENT_RING_CAPACITY = 16;

/// Maximum configurable descriptor count per submission and completion ring.
inline constexpr usize EVENT_RING_MAX_CAPACITY = 256;

/// Default size in bytes of the pinned shared VMO backing a 16-entry EventRing.
inline constexpr usize EVENT_RING_VMO_BYTES = 4096;

/// Decodes the requested ring capacity from |options|, or returns 0 when unknown bits are set.
[[nodiscard]]
constexpr auto ring_capacity_from_options(RingCreateOptions const options) noexcept -> usize {
    auto const raw = std::to_underlying(options);
    if ((raw & ~std::to_underlying(RingCreateOptions::CapacityMask)) != 0u) {
        return 0;
    }
    switch (raw & std::to_underlying(RingCreateOptions::CapacityMask)) {
        case 0u:
            return 16;
        case 1u:
            return 32;
        case 2u:
            return 64;
        case 3u:
            return 128;
        case 4u:
            return 256;
        default:
            return 0;
    }
}

/// Computes the page-aligned contiguous VMO byte size required for an EventRing of |capacity|
/// submission and |capacity| completion descriptors (`512` bytes of control blocks + `128 * cap`).
[[nodiscard]]
constexpr auto ring_vmo_bytes_for_capacity(usize const capacity) noexcept -> usize {
    usize const raw_bytes = 512u + capacity * 128u;
    return (raw_bytes + 4095u) & ~usize{4095u};
}

/// Packs a physical interrupt line `virq` (from `interrupt_map`) and optional trigger/polarity
/// `mode_options` (`InterruptOptions::Mode*`) into the `aux` word of `cap_import(irq_rsrc, ...)`.
[[nodiscard]]
constexpr auto pack_irq_import_aux(u32 const virq, u32 const mode_options = 0u) noexcept -> u64 {
    return (static_cast<u64>(mode_options) << 32u) | static_cast<u64>(virq);
}

/// Auxiliary selector passed to `cap_import(Uandle::Invalid, HW_TOKEN_VIRTUAL, ...)` to mint an
/// `HwToken` capability backed by a virtual interrupt source triggered via SQEs.
inline constexpr u64 HW_TOKEN_VIRTUAL = 0xFFFF'FFFF'FFFF'FFFFull;

/// Auxiliary selector passed to `cap_import(Uandle::Invalid, EVENT_SOURCE_TIMER, ...)` to mint a
/// monotonic `TimerToken` capability armed and cancelled via SQEs.
inline constexpr u64 EVENT_SOURCE_TIMER = 0xFFFF'FFFF'FFFF'FFFEull;

// Generated vDSO entry declarations from //system/public/ours/syscalls/event_ring.gni.
#include <ours/vdso_decls/event_ring.inc>

/// Convenience overload for `ring_enter` waiting without a timeout (`INSTANT_INFINITE`).
inline auto ring_enter(CapToken const ring_cap, u32 const max_submit,
                       RingEnterOptions const options, u32 *const submitted_out,
                       u32 *const cq_ready_out) -> Status {
    return ring_enter(ring_cap, max_submit, options, INSTANT_INFINITE, submitted_out, cq_ready_out);
}

/// Ergonomic `session_read` wrapper unpacking `actual_counts` into optional `actual_bytes` and
/// `actual_handles` pointers.
inline auto session_read(Uandle const session, SessionReadOptions const options, void *const bytes,
                         Uandle *const handles, u32 const num_bytes, u32 const num_handles,
                         u32 *const actual_bytes, u32 *const actual_handles,
                         Instant const deadline = 0) -> Status {
    u64 packed_counts = 0;
    auto const st = session_read(session, options, deadline, bytes, handles, num_bytes, num_handles,
                                 &packed_counts);
    if (st == Status::Ok || st == Status::BufferTooSmall) {
        if (actual_bytes != nullptr) {
            *actual_bytes = static_cast<u32>(packed_counts & 0xFFFF'FFFFull);
        }
        if (actual_handles != nullptr) {
            *actual_handles = static_cast<u32>(packed_counts >> 32u);
        }
    }
    return st;
}
} // namespace ours

#endif // #ifndef OURS_EVENT_RING_HPP
