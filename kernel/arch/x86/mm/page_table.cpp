#include <ours/arch/aspace_layout.hpp>
#include <ours/arch/x86/page_table.hpp>
#include <ours/assert.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/priv/alloc_failure.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
#include <arch/x86/tlb.hpp>

namespace ours::mm {

auto PageTable::init_mmu(Flags const flags) -> Status {
    // Through allocate_table() like every table below it, so that destroy() can give all of them
    // back through one allocator pair.
    auto const phys = allocate_table();
    if (phys == PhysAddr{}) {
        return Status::NoMemory;
    }

    m_pgd_phys = phys;
    m_flags = flags;
    return Status::Ok;
}

auto PageTable::init_mmu(PhysAddr phys_pgd, VirtAddr virt_pgd) -> Status {
    // `virt_pgd` is redundant with PhysMap's own linear map -- table() reaches
    // the same address -- so it is only accepted here to keep the call site
    // symmetric with a boot-time value it already has on hand.
    (void)virt_pgd;
    m_pgd_phys = phys_pgd;
    return Status::Ok;
}

auto PageTable::init_ept() -> Status {
    return Status::NotSupported;
}

auto PageTable::alias_to(Self &other, VirtAddr base, usize n) -> Status {
    auto const *const src = table(other.m_pgd_phys);
    auto *const dst = table(m_pgd_phys);

    auto const start_idx = ::page_tables::index(top_level(), base);
    auto const end_idx = ::page_tables::index(top_level(), base + (n - 1) * PAGE_SIZE);

    // A shallow copy of the top-level entries that cover [base, base + n):
    // this address space and `other` end up sharing the same lower-level
    // tables for that range, so a mapping either one makes later is visible
    // to both -- exactly what aliasing the kernel range into every new
    // address space needs, without walking or duplicating anything below.
    Guard<sync::SpinLock, IrqSave> guard(m_lock);
    for (auto idx = start_idx; idx <= end_idx; ++idx) {
        dst[idx] = src[idx];
    }

    return Status::Ok;
}

auto PageTable::lock_last_level(PhysAddr const pt) const -> void {
    if (!splits_large_leaves()) {
        return;
    }
    auto &ptl = phys_to_frame(pt)->as<page::MmuBody>().ptl;
    std::atomic_ref<u32> lock{ptl};
    while (true) {
        if (lock.exchange(1, std::memory_order_acquire) == 0) {
            return;
        }
        while (lock.load(std::memory_order_relaxed) != 0) {
            arch::spin_hint();
        }
    }
}

auto PageTable::unlock_last_level(PhysAddr const pt) const -> void {
    if (!splits_large_leaves()) {
        return;
    }
    auto &ptl = phys_to_frame(pt)->as<page::MmuBody>().ptl;
    std::atomic_ref<u32> lock{ptl};
    DEBUG_ASSERT(lock.load(std::memory_order_relaxed) == 1, "unlocking unheld PT lock");
    lock.store(0, std::memory_order_release);
}

auto PageTable::map_pages(VirtAddr va, PhysAddr pa, usize n, MmuFlags flags, ArchMapOptions options,
                          usize *mapped) -> Status {
    if (splits_large_leaves()) {
        ::arch::AutoInterruptDisabler irq_guard;
        if (auto const fast = try_map_single_pt(va, pa, n, flags, options, mapped)) {
            return *fast;
        }
    }
    Guard<sync::SpinLock, IrqSaveAndPreemptDisable> guard(m_lock);
    return map(va, pa, n, flags, options, mapped);
}

auto PageTable::remap_page(VirtAddr const va, PhysAddr const pa, MmuFlags const flags,
                           RemapFlush *const out_flush) -> Status {
    if (splits_large_leaves()) {
        ::arch::AutoInterruptDisabler irq_guard;
        if (auto const fast = try_remap_single_pt(va, pa, flags, out_flush)) {
            if (*fast == Status::Ok && *out_flush == RemapFlush::LocalOnly) {
                arch::x86_invlpg(va);
                *out_flush = RemapFlush::None;
            }
            return *fast;
        }
    }
    Guard<sync::SpinLock, IrqSaveAndPreemptDisable> guard(m_lock);
    auto const status = remap_one(va, pa, flags, out_flush);
    if (status == Status::Ok && *out_flush == RemapFlush::LocalOnly) {
        arch::x86_invlpg(va);
        *out_flush = RemapFlush::None;
    }
    return status;
}

/// One walk for the whole batch (X86PageTableImpl::map_frames()): the frames
/// need not be contiguous, and the walk maps each to its page and carries out
/// the caller's failure choice over the whole call.
auto PageTable::map_pages_bulk(VirtAddr va, PhysAddr *pa, usize n, MmuFlags flags,
                               ArchMapOptions options, usize *mapped) -> Status {
    if (splits_large_leaves()) {
        ::arch::AutoInterruptDisabler irq_guard;
        if (auto const fast = try_map_frames_single_pt(va, pa, n, flags, options, mapped)) {
            return *fast;
        }
    }
    Guard<sync::SpinLock, IrqSaveAndPreemptDisable> guard(m_lock);
    return map_frames(va, pa, n, flags, options, mapped);
}

auto PageTable::unmap_pages(VirtAddr va, usize n, UnmapOptions options, usize *unmapped) -> Status {
    (void)options;

    auto const status = [&] {
        if (splits_large_leaves()) {
            ::arch::AutoInterruptDisabler irq_guard;
            if (auto const fast = try_unmap_single_pt(va, n)) {
                return *fast;
            }
        }
        Guard<sync::SpinLock, IrqSaveAndPreemptDisable> guard(m_lock);
        return unmap(va, n);
    }();

    // No TLB is flushed here: ArchVmAspace::invalidate() does it, for every CPU
    // running this address space, once this has dropped the lock. That covers a
    // 2 MiB leaf the walk split at an end of the range too: the range takes at
    // least one page of it, and invalidating any address of a large page drops
    // its whole translation, and the paging-structure caches with it. The split
    // itself changed no translation, only the size of the entry.
    if (unmapped) {
        *unmapped = 0;
        if (status == Status::Ok) {
            *unmapped = n;
        }
    }
    return status;
}

auto PageTable::protect_pages(VirtAddr va, usize n, MmuFlags flags) -> Status {
    // No TLB is flushed here: ArchVmAspace::invalidate() does it, for every CPU
    // running this address space, once this has dropped the lock.
    if (splits_large_leaves()) {
        ::arch::AutoInterruptDisabler irq_guard;
        if (auto const fast = try_protect_single_pt(va, n, flags)) {
            return *fast;
        }
    }
    Guard<sync::SpinLock, IrqSaveAndPreemptDisable> guard(m_lock);
    return protect(va, n, flags);
}

auto PageTable::harvest_accessed_pages(VirtAddr const va, usize const n, bool const clear,
                                       AccessedVisitor const visit, void *const context,
                                       usize *const cleared, HarvestRuns *const runs) -> Status {
    // No TLB is flushed here: ArchVmAspace::harvest_accessed() invalidates the
    // cleared virtual runs once the page-table lock is dropped.
    auto ask = [clear, visit, context](PhysAddr const pa, usize const size) {
        return visit(context, pa, size) && clear;
    };
    if (splits_large_leaves()) {
        ::arch::AutoInterruptDisabler irq_guard;
        if (auto const fast = try_harvest_single_pt(va, n, ask, cleared, runs)) {
            return *fast;
        }
    }
    Guard<sync::SpinLock, IrqSave> guard(m_lock);
    return harvest_accessed(va, n, ask, cleared, runs);
}

auto PageTable::second_level_empty(VirtAddr const va) -> bool {
    if (splits_large_leaves() &&
        find_leaf_table_lockless(va, nullptr) == LeafTableLookup::FoundPt) {
        return false;
    }
    Guard<sync::SpinLock, IrqSave> guard(m_lock);
    return Base::second_level_empty(va);
}

/// Under m_lock, and so is free_table(). Memory given out or taken back may wake a thread
/// (WaitQueue::assert_may_notify()), so a scope that can come here holds preemption off as well.
///
/// Deliberately not alloc_frames(): taking table pages straight from the buddy would tie every
/// page-table edit to a point in boot after the buddy exists, and an edit made *while* allocating
/// from the buddy would re-enter it. alloc_page_table() picks the allocator that is up.
auto PageTable::allocate_table() -> PhysAddr {
#if MM_TEST_ALLOC_FAILURE
    if (test::AllocationFailure::hit(test::AllocationSite::PageTable)) {
        return {};
    }
#endif
    return alloc_page_table(PAGE_SIZE, PAGE_SIZE);
}

auto PageTable::free_table(PhysAddr const pa) -> void {
    free_page_table(pa, PAGE_SIZE);
}

auto PageTable::table(PhysAddr pa) -> ::page_tables::Pte * {
    return reinterpret_cast<::page_tables::Pte *>(PhysMap::phys_to_virt(pa));
}

auto PageTable::query_mapping(VirtAddr va, PhysAddr *pa, MmuFlags *flags, usize *size) -> Status {
    auto result = [&]() -> ustl::Option<::page_tables::Mapping> {
        if (splits_large_leaves()) {
            ::arch::AutoInterruptDisabler irq_guard;
            if (auto const fast = try_query_single_pt(va)) {
                return *fast;
            }
        }
        Guard<sync::SpinLock, IrqSave> guard(m_lock);
        return query(va);
    }();

    if (result.is_none()) {
        return Status::NotFound;
    }
    auto const &mapping = result.value();
    if (pa) {
        *pa = mapping.phys;
    }
    if (flags) {
        *flags = mapping.flags;
    }
    if (size) {
        *size = mapping.size;
    }
    return Status::Ok;
}

/// Frees the tables under the top-level entries covering [base, end) -- a
/// user address space's own half -- and then the root table itself.
///
/// Only for a table no CPU has loaded, since nothing here flushes a TLB: the
/// caller is ~VmAspace, which runs once the last reference to the address
/// space is gone, and that is after its last thread was switched away from
/// for good (ArchVmAspace::destroy() says why that holds).
///
/// The range must stop short of the kernel's top-level entries. alias_to()
/// copied those in from the kernel's own root, so the tables under them are
/// the kernel's, shared by every address space: freeing them would pull the
/// kernel out from under every CPU. Checked, not assumed.
auto PageTable::destroy(VirtAddr const base, VirtAddr const end) -> TableTeardown {
    DEBUG_ASSERT(m_pgd_phys != PhysAddr{0}, "destroying a page table that has no root");
    DEBUG_ASSERT(base < end, "an empty range to destroy");

    auto const first = ::page_tables::index(top_level(), base);
    auto const last = ::page_tables::index(top_level(), end - 1);
    ASSERT(last < ::page_tables::index(top_level(), KERNEL_ASPACE_BASE),
           "top-level entries {}..{} reach the kernel's, which are shared", first, last);

    Guard<sync::SpinLock, IrqSaveAndPreemptDisable> guard(m_lock);
    auto result = free_tables(first, last);
    free_table(m_pgd_phys);
    result.tables += 1;
    m_pgd_phys = PhysAddr{};
    return result;
}

} // namespace ours::mm
