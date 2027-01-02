/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_ARCH_VM_ASPACE_HPP
#define OURS_MM_ARCH_VM_ASPACE_HPP 1

#include <ours/arch/x86/io_bitmap.hpp>
#include <ours/arch/x86/page_table.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/vmas_flags.hpp>

#include <array>
#include <atomic>

#include <gktl/canary.hpp>
#include <gktl/range.hpp>

namespace ours::mm {
class TlbShootdownBatch;

class ArchVmAspace {
    using Self = ArchVmAspace;

  public:
    using Kind = VmasKind;
    using Flags = VmasFlags;
    using Teardown = PageTable::TableTeardown;

    ArchVmAspace(VirtAddr base, usize size, Kind kind);

    ~ArchVmAspace() = default;

    static auto switch_context(Self *from, Self *to) -> void;

    auto init() -> Status;

    /// Frees a user address space's page tables; see the definition. Called
    /// from ~VmAspace, never from VmAspace::destroy().
    auto destroy() -> Teardown;

    /// Maps |n| pages at |va| to the frames from |pa| on. |options| is one
    /// choice of each group of ArchMapOptions, the caller's: what happens
    /// where a page is mapped already, and what a failure part way leaves.
    /// |mapped| is how many pages from |va| the call leaves as it made them;
    /// see arch::paging::Paging::map().
    auto map(VirtAddr, PhysAddr, usize n, MmuFlags flags, ArchMapOptions options, usize *mapped)
        -> Status;

    auto map_bulk(VirtAddr, PhysAddr *, usize n, MmuFlags flags, ArchMapOptions options,
                  usize *mapped) -> Status;

    /// Atomically replaces or installs the single 4 KiB translation at |va|
    /// with |pa| and |flags|, flushing only the calling CPU's local TLB when
    /// the frame is unchanged and permissions only widened, and running a full
    /// shootdown when the frame changed, permissions narrowed, or a large leaf
    /// was split.
    auto remap(VirtAddr va, PhysAddr pa, MmuFlags flags) -> Status;

    auto unmap(VirtAddr, usize n, UnmapOptions options, usize *unmapped,
               TlbShootdownBatch *batch = nullptr) -> Status;

    /// Takes permissions away and never gives one: each entry keeps only the
    /// permissions it has that are also in the flags. A permission is added by
    /// mapping the page again (remap), which names the frame.
    auto protect(VirtAddr, usize n, MmuFlags, TlbShootdownBatch *batch = nullptr) -> Status;

    /// Whether a 2 MiB leaf could be written where |va| is: the entry for its
    /// 2 MiB of addresses is empty. Only a user address space's page table
    /// splits its large leaves, so only there may one be written.
    [[nodiscard]]
    auto large_leaf_slot_empty(VirtAddr va) -> bool;

    /// The frame, flags and leaf size |va| translates to; see
    /// PageTable::query_mapping().
    auto query(VirtAddr, PhysAddr *, MmuFlags *, usize *size = nullptr) -> Status;

    auto mark_accessed(VirtAddr, usize) -> Status {
        return Status::Unsupported;
    }

    /// Asks |visit|(context, pa, size) about every leaf in [va, va + n pages)
    /// whose accessed bit is set, with HarvestOptions::UpdateAge, and clears
    /// the bits it answers true for, with ResetUnaccessed as well; how many it
    /// cleared goes to |cleared|. ZapUnaccessed, which would free page tables
    /// nothing used, has no caller: NotSupported.
    ///
    /// When |batch| is provided and at least one bit was cleared, records the
    /// harvested range into |batch| for coalesced TLB invalidation.
    auto harvest_accessed(VirtAddr va, usize n, HarvestOptions action, AccessedVisitor visit,
                          void *context, usize *cleared, TlbShootdownBatch *batch = nullptr)
        -> Status;

    /// Drops every translation of this address space that a CPU running it
    /// may hold, in one shootdown: for a change too scattered to name page by
    /// page, an accessed-bit harvest. A user address space's only; see the
    /// definition.
    auto invalidate_all() -> void;

    /// Drops any stale translation for |va| from the calling CPU's local TLB.
    auto invalidate_local(VirtAddr va) -> void;

    /// The CPUs whose CR3 holds this address space's page table right now.
    /// A snapshot: by the time it is read a CPU may have switched in or out.
    auto active_cpus() const -> CpuMask;

    FORCE_INLINE
    auto pgd_phys() const -> PhysAddr {
        return m_page_table.pgd_phys();
    }

    /// Lets ring 3 use the I/O ports [base, base + count) on every thread that
    /// runs in this address space, on every CPU, once this returns; see
    /// IoBitmap::open(). The caller has checked the ports against a resource.
    /// A user address space's only: the kernel's is loaded under every kernel
    /// thread, and ring 0 is not asked about ports.
    [[nodiscard]]
    auto open_ioports(u32 base, u32 count) -> Status;

    /// Refuses those ports to ring 3 again; see IoBitmap::close().
    [[nodiscard]]
    auto close_ioports(u32 base, u32 count) -> Status;

  private:
    friend class TlbShootdownBatch;
    ArchVmAspace(ArchVmAspace const &) = delete ("it owns a page table that CPUs run on");
    auto operator=(ArchVmAspace const &)
        -> ArchVmAspace & = delete ("it owns a page table that CPUs run on");

    /// Drops every cached translation of the |n| pages at |va| that a CPU
    /// running this address space may hold, and returns once they all have:
    /// the TLB shootdown. See the definition.
    auto invalidate(VirtAddr va, usize n) -> void;

    /// Invalidates [va, va + n pages), synchronizes all online CPUs so any
    /// lockless IRQ-RCU single-PT walk has completed, and frees the unlinked
    /// user page-table frames in |reclaimed|.
    auto invalidate_and_reclaim(VirtAddr va, usize n, PmFrame::List &reclaimed) -> void;

    gktl::Canary m_canary;

    u16 m_pcid;
    Kind m_kind;
    /// The CPUs whose CR3 holds this page table, and so the only ones whose
    /// TLB can hold a translation from it: a CPU that loads another root
    /// flushes every translation this one fed it (no PCID is ever allocated,
    /// and user leaves are never Global). Each CPU sets and clears its own bit,
    /// in switch_context(); anyone may read it. The same CPUs are the ones
    /// whose TSS may open |m_io_bitmap|'s ports, which is how a change to them
    /// knows whom to reload; a CPU midway through switching away, whose bit
    /// is already clear, is covered by the switch itself (switch_context()).
    std::atomic<CpuMask> m_active_cpus;
    gktl::Range<VirtAddr> m_range;
    PageTable m_page_table;
    /// The I/O ports ring 3 may use in this address space, which
    /// switch_context() loads into each CPU's TSS as it switches here.
    IoBitmap m_io_bitmap;
};

/// Stack-allocated gather buffer coalescing TLB shootdowns across multiple
/// mappings and views during a single VMO range change. Page-table spin locks
/// are released after each mapping edit, and flush() issues at most one
/// cross-CPU synchronize IPI across all affected active user address spaces
/// before the caller releases the VMO lock.
class TlbShootdownBatch final {
  public:
    TlbShootdownBatch() = default;
    ~TlbShootdownBatch() {
        flush();
    }

    TlbShootdownBatch(TlbShootdownBatch const &) = delete ("what it gathered is flushed once");
    auto operator=(TlbShootdownBatch const &)
        -> TlbShootdownBatch & = delete ("what it gathered is flushed once");

    /// Flushes all pending invalidations gathered so far. Must run with
    /// interrupts enabled and outside any page-table spin lock.
    auto flush() -> void;

  private:
    friend class ArchVmAspace;

    static constexpr usize MAX_ASPACES = 4;
    static constexpr usize MAX_RANGES = 4;

    struct PageRange {
        VirtAddr va{};
        usize pages = 0;
    };

    struct AspaceEntry {
        ArchVmAspace const *aspace = nullptr;
        PhysAddr pgd_phys{};
        usize total_pages = 0;
        usize range_count = 0;
        std::array<PageRange, MAX_RANGES> ranges{};
    };

    auto record(ArchVmAspace &aspace, VirtAddr va, usize pages) -> void;
    auto defer_tables(PmFrame::List &tables) -> void;

    std::array<AspaceEntry, MAX_ASPACES> m_entries{};
    usize m_count = 0;
    PmFrame::List m_reclaimed_tables;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_ARCH_VM_ASPACE_HPP
