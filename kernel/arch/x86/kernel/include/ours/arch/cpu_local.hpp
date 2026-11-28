/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_ARCH_CPU_LOCAL_HPP
#define OURS_ARCH_CPU_LOCAL_HPP 1

#include <ours/compiler.hpp>
#include <ours/mm/cfg.hpp>
#include <ours/types.hpp>

#include <arch/x86/fsgs.hpp>
#include <arch/x86/msr.hpp>
#include <ustl/traits/integral.hpp>
#include <ustl/traits/ptr.hpp>

namespace ours {
struct ArchCpuLocal {
    constexpr static usize DYN_FIRST_CHUNK_SIZE = 16_kb;

    constexpr static usize UNIT_ALIGN = PAGE_SIZE;

    /// Whether this architecture reserves a contiguous virtual window for
    /// per-CPU chunks (see ARCH_CPU_LOCAL_VIRT_BASE).
    ///
    /// Chunk 0 prefers the embedded physmap layout so units ride the large
    /// physmap mappings, subject to a max-distance guard matching one window
    /// slot. When this is true, later dynamic chunks map into the reserved
    /// window reproducing chunk 0's unit offsets, and chunk 0 itself falls
    /// back to page-table mapping in slot 0 if the embedded layout exceeds
    /// that distance or fails contiguous allocation. When false, only the
    /// embedded chunk 0 exists and dynamic growth is disabled.
    constexpr static bool HAS_RESERVED_WINDOW = true;

    /// `offset` is `CpuLocal::base(cpu) - CpuLocal::origin()`, not the unit
    /// base itself: %gs supplies only the distance, and the displacement of
    /// every access supplies the object's address.
    template <typename T>
    FORCE_INLINE
    static auto install(T offset) -> void {
        static_assert(ustl::traits::IsIntegralV<T> || ustl::traits::IsPtrV<T>);

        using namespace arch;
        ::arch::MsrIo::write(::arch::MsrRegAddr::IA32GsBase, offset);
    }

    /// What the base register holds right now, read from the register itself
    /// rather than from CURRENT_CPU_OFFSET -- which would need %gs to be right
    /// already.
    ///
    /// Everywhere but one place that is this CPU's offset by construction, so
    /// only CpuLocal::ScopedInstall asks: on the entry paths that cannot trust
    /// %gs it is how the value the interrupted code was running with is kept,
    /// to be put back on the way out.
    FORCE_INLINE
    static auto installed() -> isize {
        return ::arch::MsrIo::read<isize>(::arch::MsrRegAddr::IA32GsBase);
    }

    /// `handle` is the object's address in the linker template -- for a
    /// `CPU_LOCAL` variable, simply `&var`.
    template <typename Integer>
    FORCE_INLINE
    static auto read(VirtAddr handle) -> Integer {
        return ::arch::read_gs_offset<Integer>(std::to_underlying(handle));
    }

    template <typename Integer>
    FORCE_INLINE
    static auto write(VirtAddr handle, Integer value) -> void {
        ::arch::write_gs_offset<Integer>(std::to_underlying(handle), value);
    }
};

} // namespace ours

#endif // #ifndef OURS_ARCH_CPU_LOCAL_HPP
