/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_PLATFORM_PC_IOPORT_HPP
#define OURS_PLATFORM_PC_IOPORT_HPP 1

#include <ours/types.hpp>

#include <algorithm>

#include <ustl/views/span.hpp>

namespace ours::platform::pc {
/// A run of x86 I/O ports, [base, base + count).
struct IoPortRange {
    u16 base;
    u16 count;
};

/// The x86 I/O ports the kernel drives itself, which no I/O port resource grants.
///
/// Behavior: fixed at build time, sorted by base, and non-overlapping. Covers
/// kernel-owned PC devices such as the PIT, PICs, console UART, and reset port.
[[nodiscard]]
auto kernel_ioports() -> ustl::views::Span<IoPortRange const>;

/// Whether [base, base + size) shares a port with one of kernel_ioports().
///
/// Pre:
///   - `base + size` does not overflow.
[[nodiscard]]
inline auto touches_kernel_ioports(u64 const base, u64 const size) -> bool {
    auto const end = base + size;
    return std::ranges::any_of(kernel_ioports(), [base, end](IoPortRange const &range) {
        auto const range_end = u64{range.base} + range.count;
        return base < range_end && u64{range.base} < end;
    });
}
} // namespace ours::platform::pc

#endif // #ifndef OURS_PLATFORM_PC_IOPORT_HPP
