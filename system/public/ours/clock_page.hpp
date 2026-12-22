/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_CLOCK_PAGE_HPP
#define OURS_CLOCK_PAGE_HPP 1

#include <ours/types.hpp>

namespace ours {
/// Process root VMA base, matching the kernel's USER_ASPACE_BASE.
inline constexpr auto PROCESS_ASPACE_BASE = VirtAddr{0x200000};

/// Offset of the read-only clock MMIO page from a process's root VMA base: one page below the
/// kernel's default vDSO placement (`8 MiB`).
///
/// NOTE: While `TimeValues` lives inside the single shared vDSO VMO, `TimeValues::counter` is a
/// single published virtual address read by every process, so `userboot` and `launch` must map the
/// clock page at the same offset. Once `TimeValues` moves to a per-process `vvar` data page, this
/// fixed offset can be retired in favor of mapping relative to each process's `vdso_base`.
inline constexpr auto CLOCK_PAGE_OFFSET_FROM_ROOT = u64{(u64{8} << 20) - u64{4096}};

/// The published clock MMIO page base in every process.
inline constexpr auto CLOCK_PAGE_BASE = PROCESS_ASPACE_BASE + CLOCK_PAGE_OFFSET_FROM_ROOT;

/// Offset of the monotonic counter register within the clock MMIO page.
inline constexpr auto CLOCK_COUNTER_OFFSET = u64{0xf0};

/// The published virtual address of the monotonic counter word.
inline constexpr auto CLOCK_COUNTER_VA = CLOCK_PAGE_BASE + CLOCK_COUNTER_OFFSET;

/// Returns the root-VMA-relative mapping offset for the clock page.
[[nodiscard]]
constexpr auto clock_page_offset() -> usize {
    return static_cast<usize>(CLOCK_PAGE_OFFSET_FROM_ROOT);
}
} // namespace ours

#endif // #ifndef OURS_CLOCK_PAGE_HPP
