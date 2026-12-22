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
/// Default rights granted on newly created `EventRing` and logical `Endpoint` handles.
inline constexpr Rights RING_DEFAULT_RIGHTS = Rights::Read | Rights::Write | Rights::Transfer |
                                              Rights::Duplicate | Rights::Mint | Rights::Destroy;

/// Default rights granted on physical IRQ, timer, and signal observer handles minted via
/// `event_source_create`.
inline constexpr Rights EVENT_SOURCE_DEFAULT_RIGHTS =
    Rights::Read | Rights::Transfer | Rights::Duplicate | Rights::Destroy;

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
/// `mode_options` (`InterruptOptions::Mode*`) into the `aux` word of
/// `event_source_create(irq_rsrc, ...)`.
[[nodiscard]]
constexpr auto pack_irq_source_aux(u32 const virq, u32 const mode_options = 0u) noexcept -> u64 {
    return (static_cast<u64>(mode_options) << 32u) | static_cast<u64>(virq);
}

/// Auxiliary selector passed to `event_source_create(Uandle::Invalid, EVENT_SOURCE_VIRTUAL_IRQ,
/// ...)` to mint an interrupt source handle triggered via SQEs.
inline constexpr u64 EVENT_SOURCE_VIRTUAL_IRQ = 0xFFFF'FFFF'FFFF'FFFFull;

/// Auxiliary selector passed to `event_source_create(Uandle::Invalid, EVENT_SOURCE_TIMER, ...)` to
/// mint a monotonic timer source handle armed and cancelled via SQEs.
inline constexpr u64 EVENT_SOURCE_TIMER = 0xFFFF'FFFF'FFFF'FFFEull;

// Generated vDSO entry declarations from //system/public/ours/syscalls/event_ring.gni.
#include <ours/vdso_decls/event_ring.inc>

/// Convenience overload for `ring_enter` waiting without a timeout (`INSTANT_INFINITE`).
inline auto ring_enter(Uandle const ring, u32 const max_submit, RingEnterOptions const options,
                       u32 *const submitted_out, u32 *const cq_ready_out) -> Status {
    return ring_enter(ring, max_submit, options, INSTANT_INFINITE, submitted_out, cq_ready_out);
}
} // namespace ours

#endif // #ifndef OURS_EVENT_RING_HPP
