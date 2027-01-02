#include <ours/arch/aspace_layout.hpp>
#include <ours/arch/x86/page_table.hpp>
#include <ours/assert.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/priv/alloc_failure.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <arch/x86/tlb.hpp>

namespace ours::mm {
namespace {
    /// Holds preemption and hardware interrupts off across a lockless single-PT
    /// walk so ArchVmAspace::invalidate_and_reclaim()'s synchronous TLB shootdown
    /// IPI acts as a drain barrier before unlinked empty PT frames are freed.
    /// Preemption is disabled before interrupts so teardown re-enables interrupts
    /// first and delivers any pending local reschedule cleanly.
    class [[nodiscard]] PtWalkGuard final {
      public:
        PtWalkGuard() : m_preempt(task::AutoPreemptDisabler::Defer), m_irqs() {
            if (task::Thread::Current::get() != nullptr) {
                m_preempt.disable();
            }
        }
        PtWalkGuard(PtWalkGuard const &) = delete;
        auto operator=(PtWalkGuard const &) -> PtWalkGuard & = delete;
        ~PtWalkGuard() = default;

      private:
        /// Declared before m_irqs so destruction re-enables interrupts before
        /// preemption, allowing any pending local reschedule to run on exit.
        task::AutoPreemptDisabler m_preempt;
        arch::AutoInterruptDisabler m_irqs;
    };

    /// Bit 0 of page::MmuBody::ptl: per-PT spinlock is held.
    constexpr u32 PTL_LOCKED = 1u << 0;

    /// Bit 1 of page::MmuBody::ptl: this level-1 PT has been unlinked from its
    /// parent PDE and awaits deferred reclamation after TLB shootdown.
    constexpr u32 PTL_DEAD = 1u << 1;

    /// Scopes PageTable::m_reclaim_sink to a single m_lock hold so unlinked
    /// empty tables are gathered onto the caller's stack list and cleared
    /// before the lock drops.
    class ReclaimSinkGuard final {
      public:
        ReclaimSinkGuard(PmFrame::List *&sink, PmFrame::List *const target) : m_sink(sink) {
            DEBUG_ASSERT(m_sink == nullptr, "nested page-table reclaim sink");
            m_sink = target;
        }
        ~ReclaimSinkGuard() {
            m_sink = nullptr;
        }
        ReclaimSinkGuard(ReclaimSinkGuard const &) = delete;
        auto operator=(ReclaimSinkGuard const &) -> ReclaimSinkGuard & = delete;

      private:
        PmFrame::List *&m_sink;
    };
} // namespace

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
    Guard guard{m_lock, IrqSave};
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
        u32 expected = 0;
        if (lock.compare_exchange_weak(expected, PTL_LOCKED, std::memory_order_acquire,
                                       std::memory_order_relaxed)) {
            sync::spinlock::priv::note_lock_taken();
            return;
        }
        DEBUG_ASSERT((expected & PTL_DEAD) == 0, "locking dead PT {:#x} under structural lock", pt);
        while ((lock.load(std::memory_order_relaxed) & PTL_LOCKED) != 0) {
            arch::spin_hint();
        }
    }
}

auto PageTable::try_lock_last_level(PhysAddr const pt) const -> bool {
    if (!splits_large_leaves()) {
        return true;
    }
    auto &ptl = phys_to_frame(pt)->as<page::MmuBody>().ptl;
    std::atomic_ref<u32> lock{ptl};
    while (true) {
        u32 expected = lock.load(std::memory_order_relaxed);
        if ((expected & PTL_DEAD) != 0) {
            return false;
        }
        if ((expected & PTL_LOCKED) != 0) {
            arch::spin_hint();
            continue;
        }
        if (lock.compare_exchange_weak(expected, PTL_LOCKED, std::memory_order_acquire,
                                       std::memory_order_relaxed)) {
            sync::spinlock::priv::note_lock_taken();
            return true;
        }
    }
}

auto PageTable::unlock_last_level(PhysAddr const pt) const -> void {
    if (!splits_large_leaves()) {
        return;
    }
    auto &ptl = phys_to_frame(pt)->as<page::MmuBody>().ptl;
    std::atomic_ref<u32> lock{ptl};
    DEBUG_ASSERT(lock.load(std::memory_order_relaxed) == PTL_LOCKED, "unlocking unheld PT lock");
    sync::spinlock::priv::note_lock_dropped();
    lock.store(0, std::memory_order_release);
}

auto PageTable::unlock_last_level_dead(PhysAddr const pt) const -> void {
    if (!splits_large_leaves()) {
        return;
    }
    auto &ptl = phys_to_frame(pt)->as<page::MmuBody>().ptl;
    std::atomic_ref<u32> lock{ptl};
    DEBUG_ASSERT(lock.load(std::memory_order_relaxed) == PTL_LOCKED,
                 "retiring PT {:#x} without holding its lock", pt);
    sync::spinlock::priv::note_lock_dropped();
    lock.store(PTL_DEAD, std::memory_order_release);
}

auto PageTable::table_add_live(PhysAddr const pt, usize const delta) -> void {
    if (!reclaims_empty_tables()) {
        return;
    }
    auto &body = phys_to_frame(pt)->as<page::MmuBody>();
    DEBUG_ASSERT(delta <= X86_MAX_PTES - body.live_entries,
                 "PT {:#x} live_entries overflow ({} + {})", pt, body.live_entries, delta);
    body.live_entries = static_cast<u16>(body.live_entries + delta);
}

auto PageTable::table_sub_live(PhysAddr const pt, usize const delta) -> usize {
    if (!reclaims_empty_tables()) {
        return 1;
    }
    auto &body = phys_to_frame(pt)->as<page::MmuBody>();
    DEBUG_ASSERT(delta <= body.live_entries, "PT {:#x} live_entries underflow ({} - {})", pt,
                 body.live_entries, delta);
    body.live_entries = static_cast<u16>(body.live_entries - delta);
    return body.live_entries;
}

auto PageTable::table_live_count(PhysAddr const pt) const -> usize {
    if (!reclaims_empty_tables()) {
        return 1;
    }
    return phys_to_frame(pt)->as<page::MmuBody>().live_entries;
}

auto PageTable::table_set_live(PhysAddr const pt, usize const count) -> void {
    if (!reclaims_empty_tables()) {
        return;
    }
    DEBUG_ASSERT(count <= X86_MAX_PTES, "PT {:#x} live_entries out of range ({})", pt, count);
    phys_to_frame(pt)->as<page::MmuBody>().live_entries = static_cast<u16>(count);
}

auto PageTable::on_table_reclaimed(PhysAddr const pt) -> void {
    m_lock.assert_held();
    auto *const frame = phys_to_frame(pt);
    DEBUG_ASSERT(frame->is_role(page::Role::Mmu), "reclaiming non-MMU frame {:#x}", pt);
    DEBUG_ASSERT(frame->as<page::MmuBody>().deposits == nullptr,
                 "reclaiming PT {:#x} with deposits still attached", pt);
    DEBUG_ASSERT(frame->as<page::MmuBody>().live_entries == 0,
                 "reclaiming non-empty PT {:#x} ({} live entries)", pt,
                 frame->as<page::MmuBody>().live_entries);
    DEBUG_ASSERT(m_reclaim_sink != nullptr, "reclaiming PT {:#x} without reclaim sink", pt);
    m_reclaim_sink->push_back(*frame);
}

auto PageTable::map_pages(VirtAddr va, PhysAddr pa, usize n, MmuFlags flags, ArchMapOptions options,
                          usize *mapped, PmFrame::List *const reclaimed) -> Status {
    if (splits_large_leaves()) {
        PtWalkGuard const walk_guard;
        if (auto const fast = try_map_single_pt(va, pa, n, flags, options, mapped)) {
            return *fast;
        }
    }
    Guard guard{m_lock, IrqSaveAndPreemptDisable};
    ReclaimSinkGuard sink{m_reclaim_sink, reclaimed};
    return map(va, pa, n, flags, options, mapped);
}

auto PageTable::remap_page(VirtAddr const va, PhysAddr const pa, MmuFlags const flags,
                           RemapFlush *const out_flush, PmFrame::List *const reclaimed) -> Status {
    if (splits_large_leaves()) {
        PtWalkGuard const walk_guard;
        if (auto const fast = try_remap_single_pt(va, pa, flags, out_flush)) {
            if (*fast == Status::Ok && *out_flush == RemapFlush::LocalOnly) {
                arch::x86_invlpg(va);
                *out_flush = RemapFlush::None;
            }
            return *fast;
        }
    }
    Guard guard{m_lock, IrqSaveAndPreemptDisable};
    ReclaimSinkGuard sink{m_reclaim_sink, reclaimed};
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
                               ArchMapOptions options, usize *mapped,
                               PmFrame::List *const reclaimed) -> Status {
    if (splits_large_leaves()) {
        PtWalkGuard const walk_guard;
        if (auto const fast = try_map_frames_single_pt(va, pa, n, flags, options, mapped)) {
            return *fast;
        }
    }
    Guard guard{m_lock, IrqSaveAndPreemptDisable};
    ReclaimSinkGuard sink{m_reclaim_sink, reclaimed};
    return map_frames(va, pa, n, flags, options, mapped);
}

auto PageTable::unmap_pages(VirtAddr va, usize n, UnmapOptions options, usize *unmapped,
                            PmFrame::List *const reclaimed) -> Status {
    (void)options;

    auto const status = [&] {
        if (splits_large_leaves()) {
            bool needs_prune = false;
            ustl::Option<Status> fast;
            {
                PtWalkGuard const walk_guard;
                fast = try_unmap_single_pt(va, n, &needs_prune);
            }
            if (fast) {
                if (*fast == Status::Ok && needs_prune) {
                    Guard guard{m_lock, IrqSaveAndPreemptDisable};
                    ReclaimSinkGuard sink{m_reclaim_sink, reclaimed};
                    prune_empty_path(va);
                }
                return *fast;
            }
        }
        Guard guard{m_lock, IrqSaveAndPreemptDisable};
        ReclaimSinkGuard sink{m_reclaim_sink, reclaimed};
        return unmap(va, n);
    }();

    // No TLB is flushed here: ArchVmAspace::invalidate() (or
    // TlbShootdownBatch::flush()) does it for every CPU running this address
    // space once this has dropped the lock, and frees any tables gathered in
    // |reclaimed| strictly afterwards.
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
        PtWalkGuard const walk_guard;
        if (auto const fast = try_protect_single_pt(va, n, flags)) {
            return *fast;
        }
    }
    Guard guard{m_lock, IrqSaveAndPreemptDisable};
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
        PtWalkGuard const walk_guard;
        if (auto const fast = try_harvest_single_pt(va, n, ask, cleared, runs)) {
            return *fast;
        }
    }
    Guard guard{m_lock, IrqSave};
    return harvest_accessed(va, n, ask, cleared, runs);
}

auto PageTable::second_level_empty(VirtAddr const va) -> bool {
    if (splits_large_leaves()) {
        PtWalkGuard const walk_guard;
        if (find_leaf_table_lockless(va, nullptr) == LeafTableLookup::FoundPt) {
            return false;
        }
    }
    Guard guard{m_lock, IrqSave};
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
            PtWalkGuard const walk_guard;
            if (auto const fast = try_query_single_pt(va)) {
                return *fast;
            }
        }
        Guard guard{m_lock, IrqSave};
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

    Guard guard{m_lock, IrqSaveAndPreemptDisable};
    auto result = free_tables(first, last);
    free_table(m_pgd_phys);
    result.tables += 1;
    m_pgd_phys = PhysAddr{};
    return result;
}

} // namespace ours::mm
