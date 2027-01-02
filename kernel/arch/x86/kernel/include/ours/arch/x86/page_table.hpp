/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_ARCH_X86_PAGE_TABLE_HPP
#define OURS_ARCH_X86_PAGE_TABLE_HPP 1

#include <ours/mm/page_table_deposits.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/types.hpp>
#include <ours/status.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/types.hpp>

#include <arch/paging/arch_mmu_flags.hpp>
#include <lockdep/lock_class.hpp>
#include <page_tables/mmu_format.hpp>
#include <page_tables/page_tables.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::mm {

/// x86's `ArchVmAspace::m_page_table`: owns one hardware page-table tree
/// (a plain PhysAddr to its root, nothing more) and the lock over it, and is
/// everything ArchVmAspace needs on top: init, aliasing the kernel range into
/// a new address space, and the mapping operations.
///
/// The walks are x86's own, in the base this class derives from
/// (page_tables::X86PageTableImpl): this class owns the root and the lock and
/// calls them under it, and they ask it how a table is reached (PhysMap),
/// what an entry's bits mean (MmuFormat), where tables come from and go to,
/// and whether its 2 MiB leaves split (PageTableDeposits).
///
/// Four-level (PML4) paging only; LA57 is not wired (see
/// //kernel/arch/x86/mm/mmu.cpp's `#if PAGING_LEVEL == 5`, which no build
/// defines).
class PageTable final: public ::page_tables::X86PageTableImpl<PageTable> {
    friend class ::page_tables::X86PageTableImpl<PageTable>;
    using Self = PageTable;
    using Base = ::page_tables::X86PageTableImpl<PageTable>;

  public:
    using TableTeardown = ::page_tables::TableTeardown;
    using RemapFlush = ::page_tables::RemapFlush;
    using HarvestRuns = ::page_tables::HarvestRuns;

    /// What kind of table this is, fixed when it is made.
    enum class Flags : u8 {
        None = 0,

        /// Its 2 MiB leaves are mapped with a table set aside for each and are
        /// split into it when a change covers part of one
        /// (PageTableDeposits): a user address space's, whose mappings change
        /// in part. The kernel's are not: its large leaves are boot's, never
        /// changed in part (decision D5 of .agents/tasks/archive/2610/large-pages).
        SplitsLargeLeaves = 0_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

    PageTable() = default;
    ~PageTable() = default;

    PageTable(PageTable const &) = delete ("it owns its root table");
    auto operator=(PageTable const &) -> PageTable & = delete ("it owns its root table");

    /// Allocate a fresh root table for a brand-new address space, of the kind
    /// |flags| says.
    auto init_mmu(Flags flags) -> Status;

    /// Adopt a root table that already exists (the kernel's, handed down
    /// from kernel.phys) instead of allocating one.
    auto init_mmu(PhysAddr phys_pgd, VirtAddr virt_pgd) -> Status;

    /// Second-level (EPT) translation for guest address spaces. Not
    /// implemented yet -- always returns Status::NotSupported.
    auto init_ept() -> Status;

    /// Map `n` pages of `other`'s translation, starting at `base`, into this
    /// table at the same virtual range. Used to give every non-kernel
    /// address space the kernel's own mappings without switching CR3 on
    /// every kernel/user transition.
    auto alias_to(Self &other, VirtAddr base, usize n) -> Status;

    FORCE_INLINE
    auto pgd_phys() const -> PhysAddr {
        return m_pgd_phys;
    }

    auto map_pages(VirtAddr va, PhysAddr pa, usize n, MmuFlags flags, ArchMapOptions options,
                   usize *mapped, PmFrame::List *reclaimed = nullptr) -> Status;

    auto remap_page(VirtAddr va, PhysAddr pa, MmuFlags flags, RemapFlush *out_flush,
                    PmFrame::List *reclaimed = nullptr) -> Status;

    auto map_pages_bulk(VirtAddr va, PhysAddr *pa, usize n, MmuFlags flags, ArchMapOptions options,
                        usize *mapped, PmFrame::List *reclaimed = nullptr) -> Status;

    auto unmap_pages(VirtAddr va, usize n, UnmapOptions options, usize *unmapped,
                     PmFrame::List *reclaimed = nullptr) -> Status;

    /// Takes permissions away and never gives one; see
    /// X86PageTableImpl::protect().
    auto protect_pages(VirtAddr va, usize n, MmuFlags flags) -> Status;

    /// Asks |visit| about every leaf in [va, va + n pages) with its accessed
    /// bit set, and clears the bit when the answer is true and |clear| is; see
    /// X86PageTableImpl::harvest_accessed().
    auto harvest_accessed_pages(VirtAddr va, usize n, bool clear, AccessedVisitor visit,
                                void *context, usize *cleared, HarvestRuns *runs = nullptr)
        -> Status;

    /// Whether the 2 MiB entry |va| falls under is empty, so that a 2 MiB leaf
    /// could be written there; see X86PageTableImpl::second_level_empty().
    [[nodiscard]]
    auto second_level_empty(VirtAddr va) -> bool;

    /// What |va| translates to: its frame, its flags, and the size of the leaf
    /// that maps it, each written when its pointer is not null.
    auto query_mapping(VirtAddr va, PhysAddr *pa, MmuFlags *flags, usize *size = nullptr) -> Status;

    /// Frees every table under the top-level entries covering [base, end) and
    /// then the root table, leaving this object with no table at all; see
    /// the definition for when that is safe.
    auto destroy(VirtAddr base, VirtAddr end) -> TableTeardown;

  private:
    // What the walks of X86PageTableImpl ask of this kind of table.
    using Format = ::page_tables::MmuFormat;

    static constexpr auto top_level() -> ::page_tables::PageTableLevel {
        return ::page_tables::PageTableLevel::PageMapLevel4;
    }

    [[nodiscard]]
    auto root() const -> PhysAddr {
        return m_pgd_phys;
    }

    /// The table at |pa|, through PhysMap.
    [[nodiscard]]
    static auto table(PhysAddr pa) -> ::page_tables::Pte *;

    /// A user address space's table: its 2 MiB leaves each have a table set
    /// aside in PageTableDeposits.
    [[nodiscard]]
    auto splits_large_leaves() const -> bool {
        return !!(m_flags & Flags::SplitsLargeLeaves);
    }

    [[nodiscard]]
    static auto withdraw_table(PhysAddr owner) -> PhysAddr {
        return PageTableDeposits{}.withdraw(owner);
    }

    static auto discard_table(PhysAddr owner) -> void {
        PageTableDeposits{}.discard(owner);
    }

    [[nodiscard]]
    static auto reserve_table(PhysAddr owner) -> bool {
        return PageTableDeposits{}.reserve(owner);
    }

    static auto discard_all_tables(PhysAddr owner) -> void {
        PageTableDeposits{}.discard_all(owner);
    }

    /// A zeroed table from alloc_page_table(), or 0.
    [[nodiscard]]
    static auto allocate_table() -> PhysAddr;

    /// allocate_table()'s mirror.
    static auto free_table(PhysAddr pa) -> void;

    /// Per-level-1-PT lock hooks for user address spaces (SplitsLargeLeaves).
    /// Always called with interrupts disabled (either under m_lock's IrqSave or
    /// under PageTable's IRQ-off walk guard on the lockless single-PT fast paths).
    auto lock_last_level(PhysAddr pt) const -> void;
    [[nodiscard]]
    auto try_lock_last_level(PhysAddr pt) const -> bool;
    auto unlock_last_level(PhysAddr pt) const -> void;
    auto unlock_last_level_dead(PhysAddr pt) const -> void;

    /// Empty user PT reclamation hooks backed by page::MmuBody::live_entries.
    [[nodiscard]]
    auto reclaims_empty_tables() const -> bool {
        return splits_large_leaves();
    }
    auto table_add_live(PhysAddr pt, usize delta) -> void;
    auto table_sub_live(PhysAddr pt, usize delta) -> usize;
    [[nodiscard]]
    auto table_live_count(PhysAddr pt) const -> usize;
    auto table_set_live(PhysAddr pt, usize count) -> void;
    auto on_table_reclaimed(PhysAddr pt) -> void;

    /// Held with interrupts off. Its holders include the page fault path,
    /// which reaches it from the #PF handler with interrupts still off, and
    /// init_vmm(), which re-protects the kernel image's mappings before
    /// InitLevel::Threading gives the boot CPU a thread whose preemption
    /// could be held off. Holding it with interrupts on anywhere else would
    /// let a holder be preempted, and the next thread on this CPU to map or
    /// fault in the same address space spin on a lock its own CPU holds.
    lockdep::Lock<sync::SpinLock> m_lock{lockdep::lock_class<struct PageTableLock>};
    /// Stack-owned list receiving unlinked empty user PT frames while m_lock is
    /// held; cleared before m_lock drops so frames are freed strictly after TLB
    /// shootdown and online-CPU synchronization.
    PmFrame::List *m_reclaim_sink TA_GUARDED(m_lock) = nullptr;
    PhysAddr m_pgd_phys{};
    Flags m_flags = Flags::None;
};

} // namespace ours::mm

#endif // #ifndef OURS_ARCH_X86_PAGE_TABLE_HPP
