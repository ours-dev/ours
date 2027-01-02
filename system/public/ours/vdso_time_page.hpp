/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_VDSO_TIME_PAGE_HPP
#define OURS_VDSO_TIME_PAGE_HPP 1

#include <ours/types.hpp>

#include <limits>
#include <type_traits>

#include <cstddef>

namespace ours {
/// Process root VMA base, matching the kernel's USER_ASPACE_BASE.
inline constexpr auto PROCESS_ASPACE_BASE = VirtAddr{0x200000};

/// Offset of the read-only `VdsoTimePage` RAM page from a process's root VMA base: two pages below
/// the kernel's default vDSO placement (`8 MiB`).
inline constexpr auto VDSO_TIME_PAGE_OFFSET_FROM_ROOT = u64{(u64{8} << 20) - u64{2 * 4096}};

/// User virtual address of the shared read-only `VdsoTimePage` in every process.
inline constexpr auto VDSO_TIME_PAGE_BASE = PROCESS_ASPACE_BASE + VDSO_TIME_PAGE_OFFSET_FROM_ROOT;

/// Offset of the optional read-only MMIO counter page from a process's root VMA base: one page
/// below the kernel's default vDSO placement (`8 MiB`). Mapped only when `ClockReadMode::Mmio64`
/// is used.
inline constexpr auto VDSO_MMIO_COUNTER_OFFSET_FROM_ROOT = u64{(u64{8} << 20) - u64{4096}};

/// User virtual address of the optional read-only MMIO counter page when mapped.
inline constexpr auto VDSO_MMIO_COUNTER_BASE =
    PROCESS_ASPACE_BASE + VDSO_MMIO_COUNTER_OFFSET_FROM_ROOT;

/// Returns the root-VMA-relative mapping offset for `VdsoTimePage`.
[[nodiscard]]
constexpr auto vdso_time_page_offset() -> usize {
    return static_cast<usize>(VDSO_TIME_PAGE_OFFSET_FROM_ROOT);
}

/// Returns the root-VMA-relative mapping offset for the optional MMIO counter page.
[[nodiscard]]
constexpr auto vdso_mmio_counter_offset() -> usize {
    return static_cast<usize>(VDSO_MMIO_COUNTER_OFFSET_FROM_ROOT);
}

/// How Ring 3 reads the raw hardware counter backing the monotonic clock.
enum class ClockReadMode : u32 {
    /// No user-accessible counter is active; the vDSO traps into the kernel.
    SyscallFallback = 0,
    /// x86-64 invariant TSC read via serialized `lfence; rdtsc; lfence`.
    X86Tsc = 1,
    /// AArch64 virtual counter read via `cntvct_el0`.
    ArmCntvct = 2,
    /// RISC-V time CSR read via `rdtime`.
    RiscvRdtime = 3,
    /// 64-bit counter register inside the mapped read-only MMIO page at
    /// `VDSO_MMIO_COUNTER_BASE + mmio_counter_offset`.
    Mmio64 = 4,
};

inline constexpr auto VDSO_TIME_PAGE_MAGIC = u64{0x5644'534F'5449'4D45ULL};
inline constexpr auto VDSO_TIME_PAGE_VERSION = u32{1};

/// Hardware-agnostic shared RAM page owned by `kernel/kernel/time` and mapped read-only into
/// Ring 3 at `VDSO_TIME_PAGE_BASE`.
///
/// The kernel updates this structure directly through its kernel physmap pointer using an
/// odd-then-even sequence protocol on `seq`: even means all fields agree with each other, odd
/// means an update is in progress. Ring 3 samples the counter selected by `mode` inside the
/// sequence loop so a concurrent clock-source switch never pairs one counter with another source's
/// anchor or ratio.
struct VdsoTimePage {
    u64 magic;
    u32 version;
    /// Active counter read mode (`std::to_underlying(ClockReadMode)`).
    u32 mode;
    u64 seq;
    u64 cycle_base;
    i64 mono_ns_base;
    u32 ns_numerator;
    u32 ns_denominator;
    u64 ticks_per_second;
    i64 mono_to_utc_offset_ns;
    u64 mmio_counter_offset;

    /// Returns `mode` decoded as a `ClockReadMode`.
    [[nodiscard]]
    constexpr auto read_mode() const noexcept -> ClockReadMode {
        return static_cast<ClockReadMode>(mode);
    }
};

static_assert(std::is_standard_layout_v<VdsoTimePage>);
static_assert(std::is_trivially_copyable_v<VdsoTimePage>);
static_assert(offsetof(VdsoTimePage, magic) == 0);
static_assert(offsetof(VdsoTimePage, version) == 8);
static_assert(offsetof(VdsoTimePage, mode) == 12);
static_assert(offsetof(VdsoTimePage, seq) == 16);
static_assert(offsetof(VdsoTimePage, cycle_base) == 24);
static_assert(offsetof(VdsoTimePage, mono_ns_base) == 32);
static_assert(offsetof(VdsoTimePage, ns_numerator) == 40);
static_assert(offsetof(VdsoTimePage, ns_denominator) == 44);
static_assert(offsetof(VdsoTimePage, ticks_per_second) == 48);
static_assert(offsetof(VdsoTimePage, mono_to_utc_offset_ns) == 56);
static_assert(offsetof(VdsoTimePage, mmio_counter_offset) == 64);
static_assert(sizeof(VdsoTimePage) == 72);

namespace vdso_time_detail {
    /// Scales a 64-bit tick delta by `numerator / denominator`, rounding up through a 96-bit
    /// intermediate and saturating at `u64::max()`.
    [[nodiscard]]
    constexpr auto scale_ticks_round_up(u64 const delta, u32 const numerator, u32 const denominator)
        -> u64 {
        constexpr auto BITS = usize{32};
        constexpr auto MASK = u64{0xffff'ffffULL};
        constexpr auto LIMIT = std::numeric_limits<u64>::max();

        auto high = static_cast<u64>(numerator) * (delta >> BITS);
        auto low = static_cast<u64>(numerator) * (delta & MASK);
        high += low >> BITS;
        low &= MASK;

        auto const high_quotient = high / denominator;
        auto const high_remainder = high % denominator;
        constexpr auto OVERFLOW_HIGH = LIMIT >> BITS;
        if (high_quotient > OVERFLOW_HIGH) {
            return LIMIT;
        }

        low |= high_remainder << BITS;
        auto const result = (high_quotient << BITS) | (low / denominator);
        if (result >= LIMIT) {
            return LIMIT;
        }
        if ((low % denominator) != 0) {
            return result + 1;
        }
        return result;
    }
} // namespace vdso_time_detail

/// Converts a raw counter sample |cycle| to a monotonic `Instant` using the snapshotted |page|.
///
/// Behavior: unsigned subtraction preserves deltas across 64-bit counter wraparound; scaling
/// rounds up through a 96-bit intermediate and saturates at `Instant::max()`.
[[nodiscard]]
constexpr auto monotonic_from(VdsoTimePage const &page, u64 const cycle) -> Instant {
    if (page.ns_denominator == 0) {
        return page.mono_ns_base;
    }
    auto const delta = cycle - page.cycle_base;
    auto const scaled =
        vdso_time_detail::scale_ticks_round_up(delta, page.ns_numerator, page.ns_denominator);
    auto const sum = static_cast<__int128>(page.mono_ns_base) + static_cast<__int128>(scaled);
    constexpr auto MAX_INSTANT = std::numeric_limits<Instant>::max();
    if (sum > MAX_INSTANT) {
        return MAX_INSTANT;
    }
    return static_cast<Instant>(sum);
}
} // namespace ours

#endif // #ifndef OURS_VDSO_TIME_PAGE_HPP
