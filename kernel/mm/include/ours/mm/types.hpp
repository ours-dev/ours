/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_TYPES_HPP
#define OURS_MM_TYPES_HPP 1

#include <ours/mm/cfg.hpp>
#include <ours/panic.hpp>
#include <ours/types.hpp>

#include <utility>

#include <arch/paging/controls.hpp>
#include <arch/paging/mmu_flags.hpp>
#include <gktl/range.hpp>
#include <ustl/option.hpp>
#include <ustl/views/span.hpp>

namespace ours::mm {
// Qualified from the global namespace on purpose. Inside `namespace ours::mm`
// an unqualified `arch::` finds `ours::arch` first, and `ours::arch` really
// does exist -- ours/mm/cfg.hpp declares it. This compiled before only
// because <arch/paging/...> was included ahead of every ours/ header, so
// `ours::arch` had not been declared yet at this point in the file. That is
// not something an include order should be load-bearing for.
using ::arch::paging::HarvestOptions;
/// The page table's insertion and rollback options. The VMM's MapOptions
/// governs mapping creation and the choice of pages to install.
using ArchMapOptions = ::arch::paging::MapOptions;
using ::arch::paging::MmuFlags;
using ::arch::paging::UnmapOptions;

/// What a harvest of accessed bits asks about each leaf it finds with the bit
/// set: the memory the leaf maps, |pa|, and the leaf's size. True to have the
/// bit cleared, false to leave it for another harvest to see. Called under the
/// page table's spin lock, with interrupts off, so it may take only a spin
/// lock (a node's page queues') and must not sleep.
using AccessedVisitor = bool (*)(void *context, PhysAddr pa, usize size);

enum class ZoneType : u32 {
    Dma,
    Dma32,
    Normal,
    Movable,
    Dynamic,
    Count,
};

constexpr auto NR_ZONES_PER_NODE = std::to_underlying(ZoneType::Count);

enum class MigrateType : u32 {
    Unmovable,
    Movable,
    Reclaimable,
    Count,
};

constexpr auto NR_MIGRATION_TYPES = std::to_underlying(MigrateType::Count);

/// `SecNum` is a shordhand of section table entry
///
/// A address has been seen like the following layout:
///     | Top section index | ... | leaf section index | Control flags |
using Pfn = usize;
using Vpn = usize;
using SecNum = usize;

FORCE_INLINE
constexpr auto pfn_to_phys(Pfn pfn) -> PhysAddr {
    return PhysAddr(pfn << PAGE_SHIFT);
}

FORCE_INLINE
constexpr auto phys_to_pfn(PhysAddr const phys_addr) -> Pfn {
    return std::to_underlying(phys_addr) >> PAGE_SHIFT;
}

/// A rounded base and a byte count, rather than two addresses.
struct PageRange {
    VirtAddr base;
    usize size;
};

/// Expands [base, base + size) outward to page boundaries, or returns NONE
/// when |size| is zero or rounding would overflow the address space.
[[nodiscard]]
FORCE_INLINE
constexpr auto resolve_page_range(VirtAddr const base, usize const size)
    -> ustl::Option<PageRange> {
    if (size == 0) {
        return ustl::NONE;
    }
    auto const raw_base = std::to_underlying(base);
    if (size > ~usize{0} - raw_base) {
        return ustl::NONE;
    }
    auto const raw_end = raw_base + size;
    if (raw_end > ~usize{0} - (PAGE_SIZE - 1)) {
        return ustl::NONE;
    }
    auto const aligned_base = raw_base & ~(PAGE_SIZE - 1);
    auto const aligned_end = (raw_end + (PAGE_SIZE - 1)) & ~(PAGE_SIZE - 1);
    return ustl::some(PageRange{VirtAddr{aligned_base}, aligned_end - aligned_base});
}

enum class VmasFlags : usize;

/// Forward declarations.
/// Main classes for physical memory management.
///
/// PmFrame/VmPage/PmFolio are aliases of PageFrame (pm_frame.hpp), so they are
/// forward-declared through it rather than as classes of their own.
class PageFrame;
using PmFrame = PageFrame;
using PmFolio = PageFrame;
using Slab = PageFrame;
class PmZone;
class PmNode;
class MemCache;

/// Auxiliary classes for physical memory management.
class FrameQueue;

/// Main classes for virtual memory management.
class ArchVmAspace;
class VmAspace;
class VmArea;
class VmAreaOrMapping;
class VmMapping;
using VmPage = PageFrame;
class VmObject;
class VmObjectPaged;
class VmObjectPhysical;
class VmCowPages;
class VmPageSpliceList;

/// What an operation on a range of a node's pages does to the page tables of
/// every mapping of them, of every object over the node
/// (VmCowPages::range_change_locked()). Done under the node's lock, so that
/// no fault can map the pages again before the operation is over.
enum class RangeOp : u8 {
    /// Write comes off the entries, which keep Read and Execute; the mappings'
    /// records keep Write, so that a write faults and is resolved. For pages
    /// about to be shared: a clone.
    RemoveWrite,
    /// The entries go; the mappings' records stay, so that the next access
    /// faults and maps whatever the node holds then. For pages about to leave
    /// the node: take_pages().
    Unmap,
};
} // namespace ours::mm

#endif // #ifndef OURS_MM_TYPES_HPP
