/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_PLATFORM_INIT_HPP
#define OURS_PLATFORM_INIT_HPP 1

#include <ours/init.hpp>

#include <gktl/init_hook.hpp>

// Used by the operator+/- below; this header relied on some other include
// happening to drag it in.
#include <ustl/traits/underlying.hpp>

namespace ours {
constexpr static auto DELTA_BETWEEN_PLATFORM_INIT_LEVELS = 0x100;

enum class PlatformInitLevel {
    /// Platform-specific early initialization. Listeners at this level only initialize members
    /// without allocating: it runs before memory management, so dynamic allocation is unavailable,
    /// and concurrent access needs lock-free synchronization.
    StartUp = usize(gktl::InitLevel::PlatformEarlyInternal),

    /// Preparation for Physical Memory Manager (PMM) initialization: collects the platform's memory
    /// topology metadata (NUMA nodes and proximity domains, reserved regions, heterogeneous ranges
    /// such as HBM or persistent memory). It completes before the PMM initializes its allocators
    /// and stores what it gathers in pre-allocated architecture-specific buffers rather than the
    /// heap.
    PrePmm = StartUp + DELTA_BETWEEN_PLATFORM_INIT_LEVELS,

    Pmm = PrePmm + DELTA_BETWEEN_PLATFORM_INIT_LEVELS,
};

FORCE_INLINE
constexpr static auto operator+(PlatformInitLevel level, i32 offset) -> PlatformInitLevel {
    return PlatformInitLevel(ustl::traits::UnderlyingTypeT<PlatformInitLevel>(level) + offset);
}

FORCE_INLINE
constexpr static auto operator-(PlatformInitLevel level, i32 offset) -> PlatformInitLevel {
    return PlatformInitLevel(ustl::traits::UnderlyingTypeT<PlatformInitLevel>(level) - offset);
}

INIT_CODE FORCE_INLINE
constexpr static auto set_platform_init_level(PlatformInitLevel level) -> void {
    gktl::set_init_level(gktl::InitLevel(level), DELTA_BETWEEN_PLATFORM_INIT_LEVELS);
}

/// The followings are private to platform code.

INIT_CODE
auto platform_init_pmm() -> void;

/// The followings just be public to `start_kernel`

extern "C" INIT_CODE
auto init_platform_early() -> void;

extern "C" INIT_CODE
auto init_platform() -> void;

} // namespace ours

#endif // #ifndef OURS_PLATFORM_INIT_HPP