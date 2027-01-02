/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <utility>

#include "vdso_export.hpp"
#include <ours/vdso_time_page.hpp>
#include <ours/version.hpp>
#include <ours/version_build.hpp>

/// Hidden kernel trap stubs generated beside the other vDSO stubs.
extern "C" auto ours_clock_get_monotonic_via_kernel() -> ours::Instant;
extern "C" auto ours_ticks_per_second_via_kernel() -> u64;
extern "C" auto ours_boot_offset_via_kernel() -> i64;

namespace {
constexpr u32 MAX_SEQLOCK_SPINS = 1024;
constexpr u64 MMIO_PAGE_SIZE = 4096;

auto spin_pause() -> void {
#if defined(__x86_64__) || defined(__i386__)
    asm volatile("pause" ::: "memory");
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#elif defined(__riscv)
    asm volatile("nop" ::: "memory");
#endif
}

auto time_page() -> ours::VdsoTimePage const & {
    return *reinterpret_cast<ours::VdsoTimePage const *>(
        std::to_underlying(ours::VDSO_TIME_PAGE_BASE));
}

/// Samples the hardware counter selected by |mode| inside the SeqLock loop so a concurrent clock
/// source switch can never pair one source's counter with another source's anchor or ratio.
auto sample_counter(ours::ClockReadMode const mode, u64 const mmio_offset, u64 &out_cycle) -> bool {
    switch (mode) {
        case ours::ClockReadMode::X86Tsc: {
#if defined(__x86_64__)
            u32 low = 0;
            u32 high = 0;
            // Serialize RDTSC against both the opening and closing SeqLock loads.
            asm volatile("lfence\n\trdtsc\n\tlfence" : "=a"(low), "=d"(high)::"memory");
            out_cycle = (static_cast<u64>(high) << 32) | low;
            return true;
#else
            return false;
#endif
        }
        case ours::ClockReadMode::ArmCntvct: {
#if defined(__aarch64__)
            u64 val = 0;
            asm volatile("isb\n\tmrs %0, cntvct_el0\n\tisb" : "=r"(val)::"memory");
            out_cycle = val;
            return true;
#else
            return false;
#endif
        }
        case ours::ClockReadMode::RiscvRdtime: {
#if defined(__riscv)
            u64 val = 0;
            asm volatile("rdtime %0" : "=r"(val)::"memory");
            out_cycle = val;
            return true;
#else
            return false;
#endif
        }
        case ours::ClockReadMode::Mmio64: {
            if ((mmio_offset % sizeof(u64)) != 0 || mmio_offset > MMIO_PAGE_SIZE - sizeof(u64)) {
                return false;
            }
            auto const va = std::to_underlying(ours::VDSO_MMIO_COUNTER_BASE) + mmio_offset;
            out_cycle = __atomic_load_n(reinterpret_cast<u64 const *>(va), __ATOMIC_ACQUIRE);
            return true;
        }
        case ours::ClockReadMode::SyscallFallback:
            return false;
    }
    return false;
}
} // namespace

// Collected into .vdso_data. Immutable build-time metadata stays in the vDSO image; dynamic time
// state lives in the kernel/time-owned VdsoTimePage mapped at VDSO_TIME_PAGE_BASE.
VDSO_EXPORT(u64, ours_published_version_word, 1); // NOLINT(readability-identifier-naming)
// NOLINTNEXTLINE(readability-identifier-naming)
VDSO_EXPORT_STRING(ours_kernel_version_string, OURS_KERNEL_VERSION_STRING);

extern "C" [[gnu::visibility("default")]]
auto ours_ticks_per_second() -> u64 {
    auto const &page = time_page();
    for (u32 spin = 0; spin < MAX_SEQLOCK_SPINS; ++spin) {
        auto const seq1 = __atomic_load_n(&page.seq, __ATOMIC_ACQUIRE);
        if ((seq1 & 1U) != 0U) {
            spin_pause();
            continue;
        }
        if (__atomic_load_n(&page.magic, __ATOMIC_RELAXED) != ours::VDSO_TIME_PAGE_MAGIC ||
            __atomic_load_n(&page.version, __ATOMIC_RELAXED) != ours::VDSO_TIME_PAGE_VERSION) {
            break;
        }
        auto const hz = __atomic_load_n(&page.ticks_per_second, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&page.seq, __ATOMIC_RELAXED) == seq1) {
            return hz;
        }
    }
    return ours_ticks_per_second_via_kernel();
}

extern "C" [[gnu::visibility("default")]]
auto ours_boot_offset() -> i64 {
    auto const &page = time_page();
    for (u32 spin = 0; spin < MAX_SEQLOCK_SPINS; ++spin) {
        auto const seq1 = __atomic_load_n(&page.seq, __ATOMIC_ACQUIRE);
        if ((seq1 & 1U) != 0U) {
            spin_pause();
            continue;
        }
        if (__atomic_load_n(&page.magic, __ATOMIC_RELAXED) != ours::VDSO_TIME_PAGE_MAGIC ||
            __atomic_load_n(&page.version, __ATOMIC_RELAXED) != ours::VDSO_TIME_PAGE_VERSION) {
            break;
        }
        auto const offset = __atomic_load_n(&page.mono_to_utc_offset_ns, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&page.seq, __ATOMIC_RELAXED) == seq1) {
            return offset;
        }
    }
    return ours_boot_offset_via_kernel();
}

extern "C" [[gnu::visibility("default")]]
auto ours_published_version() -> u64 {
    return __atomic_load_n(&ours_published_version_word, __ATOMIC_RELAXED);
}

extern "C" [[gnu::visibility("default")]]
auto ours_kernel_version() -> ours::KernelVersion {
    return ours_kernel_version_string;
}

extern "C" [[gnu::visibility("default")]]
auto ours_clock_get_monotonic() -> ours::Instant {
    auto const &page = time_page();
    for (u32 spin = 0; spin < MAX_SEQLOCK_SPINS; ++spin) {
        auto const seq1 = __atomic_load_n(&page.seq, __ATOMIC_ACQUIRE);
        if ((seq1 & 1U) != 0U) {
            spin_pause();
            continue;
        }
        if (__atomic_load_n(&page.magic, __ATOMIC_RELAXED) != ours::VDSO_TIME_PAGE_MAGIC ||
            __atomic_load_n(&page.version, __ATOMIC_RELAXED) != ours::VDSO_TIME_PAGE_VERSION) {
            break;
        }

        ours::VdsoTimePage copy{};
        copy.mode = __atomic_load_n(&page.mode, __ATOMIC_RELAXED);
        copy.cycle_base = __atomic_load_n(&page.cycle_base, __ATOMIC_RELAXED);
        copy.mono_ns_base = __atomic_load_n(&page.mono_ns_base, __ATOMIC_RELAXED);
        copy.ns_numerator = __atomic_load_n(&page.ns_numerator, __ATOMIC_RELAXED);
        copy.ns_denominator = __atomic_load_n(&page.ns_denominator, __ATOMIC_RELAXED);
        copy.mmio_counter_offset = __atomic_load_n(&page.mmio_counter_offset, __ATOMIC_RELAXED);

        u64 cycle = 0;
        if (!sample_counter(copy.read_mode(), copy.mmio_counter_offset, cycle)) {
            return ours_clock_get_monotonic_via_kernel();
        }

        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&page.seq, __ATOMIC_RELAXED) == seq1) {
            return ours::monotonic_from(copy, cycle);
        }
    }
    return ours_clock_get_monotonic_via_kernel();
}
