#include <ours/lockdep.hpp>
#include <ours/mm/object_cache.hpp>
#include <ours/mm/page_request.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/mm/vm_object_physical.hpp>
#include <ours/mm/vmm.hpp>

#include <algorithm>
#include <array>

#include <gktl/init_hook.hpp>
#include <ustl/iterator/function.hpp>
#include <ustl/mem/align.hpp>

namespace ours::mm {
static ObjectCache<VmMapping> VM_MAPPING_CACHE;

namespace {
    /// The one large leaf a user mapping maps a block of its object's pages
    /// with (.agents/tasks/archive/2610/large-pages): a block's size, 2 MiB, never 1 GiB
    /// (decision D3).
    constexpr usize LARGE_LEAF = VmCowPages::BLOCK_SIZE;
} // namespace

/// Gathers pages to map at consecutive addresses, and maps those that allow the same
/// access with one map_bulk() call. What was gathered is mapped by flush(), which the
/// caller ends with; before that it holds no reference and no entry, and can be dropped.
class MappingCoalescer final {
  public:
    static constexpr usize MAX_PAGES = 32;

    MappingCoalescer(ArchVmAspace &aspace, VirtAddr const va) : m_aspace(aspace), m_va(va) {}

    /// |flags| is what the entry for |frame| carries.
    [[nodiscard]]
    auto append(PhysAddr const frame, MmuFlags const flags) -> Status {
        if (m_num_frames != 0 && flags != m_flags) {
            if (auto const status = flush(); Status::Ok != status) {
                return status;
            }
        }
        m_flags = flags;
        m_frames[m_num_frames++] = frame;
        return m_num_frames == MAX_PAGES ? flush() : Status::Ok;
    }

    /// Nothing else maps where a mapping that is Publishing goes, so an entry that is
    /// there already is an error. A failure part way is undone: the batch is mapped
    /// whole or not at all.
    [[nodiscard]]
    auto flush() -> Status {
        if (m_num_frames == 0) {
            return Status::Ok;
        }
        auto const status = m_aspace.map_bulk(
            m_va, m_frames.data(), m_num_frames, m_flags,
            ArchMapOptions::ErrorIfExisting | ArchMapOptions::UndoOnFailure, nullptr);
        if (Status::Ok != status) {
            log::error("Failed to map {} pages at {}", m_num_frames, m_va);
            return status;
        }
        m_va += m_num_frames * PAGE_SIZE;
        m_num_frames = 0;
        return Status::Ok;
    }

    /// Where the next page goes, past pages mapped some other way or left out. Only
    /// after a flush().
    auto skip_to(VirtAddr const va) -> void {
        DEBUG_ASSERT(m_num_frames == 0, "pages gathered for {} would move", m_va);
        m_va = va;
    }

  private:
    ArchVmAspace &m_aspace;
    VirtAddr m_va;
    std::array<PhysAddr, MAX_PAGES> m_frames{};
    usize m_num_frames = 0;
    MmuFlags m_flags{};
};

VmMapping::VmMapping(VmArea *parent, VirtAddr base, usize size, VmaFlags vmaf,
                     ustl::Arc<VmObject> vmo, usize vmo_off, const char *name)
    : Base(gktl::magic<Self>(), base, size, vmaf | VmaFlags::Mapping, parent,
           parent->aspace().as_ptr_mut(), name)
    // Initializer order follows the member declaration order in the header.
    , m_vmo(std::move(vmo))
    , m_vmo_ofs(vmo_off)
    , m_protection_ranges() {}

auto RetiredMappings::add(VmMapping &mapping) -> void {
    mapping.retain();
    m_mappings.push_back(mapping);
}

RetiredMappings::~RetiredMappings() {
    while (!m_mappings.empty()) {
        auto &mapping = *m_mappings.begin();
        m_mappings.erase(mapping);
        mapping.m_retired_vmo = {};
        mapping.release();
    }
}

/// Out of line: the copy retains the object, which needs its whole type, and
/// vm_object.hpp includes this header rather than the other way round.
auto VmMapping::vmo() const -> ustl::Arc<VmObject> {
    SharedGuard guard{get_lock()};
    return m_vmo;
}

auto VmMapping::vmo_locked() const -> ustl::Arc<VmObject> {
    return m_vmo;
}

auto VmMapping::effective_mmu_flags(VmObject const &object, MmuFlags const access) -> MmuFlags {
    return access | cache_flags_of(object.cache_policy());
}

template <typename Op>
auto VmMapping::with_object_locked(Op &&op) -> decltype(auto) {
    if (!m_vmo) {
        return op();
    }
    if (auto *const paged = m_vmo->as_paged()) {
        Guard pages{paged->lock(), paged->lock_order()};
        Guard mappings{m_vmo->mappings_lock()};
        return op();
    }
    Guard mappings{m_vmo->mappings_lock()};
    return op();
}

auto VmMapping::create(VmArea *parent, VirtAddr base, usize size, VmaFlags vmaf,
                       ustl::Arc<VmObject> vmo, usize vmo_off, MmuFlags mmuf, State const state,
                       char const *name, ustl::Arc<Self> *out) -> Status {
    auto *const mapping =
        VM_MAPPING_CACHE.get(ALLOC_KERNEL, parent, base, size, vmaf, std::move(vmo), vmo_off, name);
    if (!mapping) {
        return Status::OutOfMem;
    }
    auto status = mapping->m_protection_ranges.init(base, size, mmuf);
    if (Status::Ok == status) {
        // Created under the parent area's lock, which is the new mapping's too.
        mapping->get_lock().assert_held();
        status = mapping->link_locked(state);
    }
    if (Status::Ok != status) {
        VM_MAPPING_CACHE.put(mapping);
        return status;
    }

    *out = ustl::Arc<Self>::adopt(mapping);
    return Status::Ok;
}

auto VmMapping::link_locked(State const state) -> Status {
    m_canary.verify<Self>();

    m_parent->get_lock().assert_held();
    if (auto const status = m_parent->link_child_locked(*this); Status::Ok != status) {
        return status;
    }
    with_object_locked([&] {
        get_lock().assert_held();
        if (m_vmo) {
            m_vmo->mappings_lock().assert_held();
            m_vmo->add_mapping_locked(*this);
        }
        set_state_locked(state);
    });
    return Status::Ok;
}

auto VmMapping::publish_locked() -> void {
    DEBUG_ASSERT(state() == State::Publishing, "published twice, or after its teardown");
    with_object_locked([&] {
        get_lock().assert_held();
        set_state_locked(State::Active);
    });
}

/// A mapping leaves every list it is on whatever its unmap did: one that stayed on
/// them would be freed there. The caller learns that the page tables may still hold
/// something.
auto VmMapping::destroy(RetiredMappings &retired) -> Status {
    m_canary.verify<Self>();

    // Once only: everything below undoes something link_locked() did once.
    if (state() == State::Inactive) {
        return Status::BadState;
    }

    m_aspace->get_lock().assert_held();
    m_aspace->on_mapping_destroyed_locked(*this);

    // The entries and the place on the object's list go in one hold of its locks: an
    // object without a mapping is one without an entry (VmObject::has_mappings()).
    // Nothing puts one in again, since populate() finds the mapping Inactive.
    auto const status = with_object_locked([&] {
        get_lock().assert_held();
        set_state_locked(State::Inactive);
        auto const unmapped =
            m_aspace->arch_aspace().unmap(base(), size() >> PAGE_SHIFT, {}, nullptr);
        if (m_vmo) {
            m_vmo->mappings_lock().assert_held();
            m_vmo->remove_mapping_locked(*this);
        }
        return unmapped;
    });
    if (Status::Ok != status) {
        log::trace("Failed to destroy Mapping with unmapping {} pages at {}", size() >> PAGE_SHIFT,
                   base());
    }

    // The mapping may outlive this, held by whoever has an Arc to it, and a mapping
    // that maps nothing has no business keeping the object's pages.
    m_retired_vmo = std::move(m_vmo);
    m_vmo = {};
    retired.add(*this);

    // Unlinking cannot fail: VmAreaOrMapping::destroy() answers only Ok.
    auto _ = Base::destroy(retired);
    return status;
}

auto VmMapping::populate(VmObject &vmo, MmuFlags const access, MapOptions const mode) -> Status {
    m_canary.verify<Self>();

    if (auto *const physical = vmo.as_physical()) {
        return populate_physical(*physical, access);
    }
    auto &paged = *vmo.as_paged();
    if (mode == MapOptions::Resident) {
        return populate_resident(paged, access);
    }

    // The provider of a page may need the object, or this address space, to supply
    // it, so the wait holds neither's lock. Anything may have happened to the pages
    // meanwhile, and the next pass looks again from the first one not mapped yet
    // (or restarts from 0 if a range change invalidated earlier pages).
    MultiPageRequest request;
    usize done = 0;
    u64 gen = 0;
    while (true) {
        if (auto const status = commit_pages(paged, access, request, done, gen);
            Status::ShouldWait != status) {
            return status;
        }
        if (auto const waited = request.wait(task::Interruptible::Yes); Status::Ok != waited) {
            return waited;
        }
    }
}

auto VmMapping::populate_physical(VmObjectPhysical &vmo, MmuFlags const access) -> Status {
    DEBUG_ASSERT(m_vmo_ofs <= vmo.size() && size() <= vmo.size() - m_vmo_ofs,
                 "a mapping of more than a physical VMO has");

    Guard guard{vmo.mappings_lock()};
    if (state() != State::Publishing) {
        return Status::BadState;
    }
    // Each page asks the object where it is, since the pages of a window of several
    // runs are not one stretch of memory.
    auto const flags = effective_mmu_flags(vmo, access);
    MappingCoalescer coalescer{m_aspace->arch_aspace(), base()};
    for (usize offset = 0; offset < size(); offset += PAGE_SIZE) {
        auto const where = vmo.locate(m_vmo_ofs + offset);
        DEBUG_ASSERT(where, "page at offset {} of a physical VMO is outside it",
                     m_vmo_ofs + offset);
        if (auto const status = coalescer.append(where->phys, flags); Status::Ok != status) {
            return status;
        }
    }
    return coalescer.flush();
}

/// The object's lock is held from the cursor to the last entry: a page found here must
/// still belong to the object when it is mapped. See VmObjectPaged::lock().
auto VmMapping::populate_resident(VmObjectPaged &vmo, MmuFlags const access) -> Status {
    Guard guard{vmo.lock(), vmo.lock_order()};
    if (state() != State::Publishing) {
        return Status::BadState;
    }
    auto cursor = vmo.lookup_cursor_locked(m_vmo_ofs, size());
    if (!cursor) {
        return cursor.unwrap_err();
    }
    // Mapped ahead of use: a page that is then used is used through the entry
    // made here, whose accessed bit records it.
    cursor->disable_mark_accessed();

    auto const flags = effective_mmu_flags(vmo, access);
    std::array<PhysAddr, MappingCoalescer::MAX_PAGES> frames{};
    for (usize done = 0; done < size();) {
        auto const va = base() + done;
        auto const left = size() - done;
        if (ustl::is_aligned(va, LARGE_LEAF) && left >= LARGE_LEAF) {
            if (auto const mapped = map_block_locked(vmo, va, access)) {
                if (Status::Ok != mapped->first) {
                    return mapped->first;
                }
                cursor->skip(LARGE_LEAF);
                done += LARGE_LEAF;
                continue;
            }
        }

        // Up to the next 2 MiB boundary only, so that a block there still maps as one
        // leaf.
        auto const boundary = ustl::round_up(va + PAGE_SIZE, LARGE_LEAF);
        auto const step = boundary > va ? std::min<usize>(left, boundary - va) : left;
        auto const run =
            cursor->maybe_pages(frames.data(), std::min<usize>(frames.size(), step >> PAGE_SHIFT));
        if (run.count == 0) {
            done += cursor->skip_absent(step);
            continue;
        }

        auto const status = m_aspace->arch_aspace().map_bulk(
            va, frames.data(), run.count, run.writable ? flags : flags & ~MmuFlags::Writable,
            ArchMapOptions::ErrorIfExisting | ArchMapOptions::UndoOnFailure, nullptr);
        if (Status::Ok != status) {
            log::error("Failed to map {} pages at {}", run.count, va);
            return status;
        }
        done += run.count * PAGE_SIZE;
    }
    return Status::Ok;
}

auto VmMapping::commit_pages(VmObjectPaged &vmo, MmuFlags const access, MultiPageRequest &request,
                             usize &done, u64 &gen) -> Status {
    Guard guard{vmo.lock(), vmo.lock_order()};
    if (state() != State::Publishing) {
        return Status::BadState;
    }
    if (done > 0 && m_range_change_gen.load(std::memory_order_relaxed) != gen) {
        // An eviction, unmap, or clone touched this mapping while we slept on a page request.
        // Drop the earlier entries and re-verify from offset 0 so Commit never publishes
        // absent or write-narrowed pages.
        if (auto const status = m_aspace->arch_aspace().unmap(base(), done >> PAGE_SHIFT,
                                                              UnmapOptions::None, nullptr);
            Status::Ok != status) {
            return status;
        }
        done = 0;
    }
    auto cursor = vmo.lookup_cursor_locked(m_vmo_ofs + done, size() - done);
    if (!cursor) {
        return cursor.unwrap_err();
    }
    cursor->disable_mark_accessed();

    auto const flags = effective_mmu_flags(vmo, access);
    MappingCoalescer coalescer{m_aspace->arch_aspace(), base() + done};
    while (done < size()) {
        auto const left = size() - done;
        auto const owned = cursor->require_owned_page(left >> PAGE_SHIFT, &request);
        if (!owned) {
            // What was found so far is counted in |done| already, so it goes in
            // before the caller waits.
            auto const flushed = coalescer.flush();
            gen = m_range_change_gen.load(std::memory_order_relaxed);
            return Status::Ok == flushed ? owned.unwrap_err() : flushed;
        }

        // A block of the object's pages at a 2 MiB boundary, with the whole of its
        // 2 MiB in this mapping, goes in as one leaf.
        auto const va = base() + done;
        if (ustl::is_aligned(va, LARGE_LEAF) && left >= LARGE_LEAF) {
            if (auto const status = coalescer.flush(); Status::Ok != status) {
                return status;
            }
            if (auto const mapped = map_block_locked(vmo, va, access)) {
                if (Status::Ok != mapped->first) {
                    return mapped->first;
                }
                done += LARGE_LEAF;
                coalescer.skip_to(base() + done);
                cursor->skip(LARGE_LEAF - PAGE_SIZE);
                continue;
            }
        }

        if (auto const status = coalescer.append(
                frame_to_phys(owned->page), owned->writable ? flags : flags & ~MmuFlags::Writable);
            Status::Ok != status) {
            return status;
        }
        done += PAGE_SIZE;
    }
    return coalescer.flush();
}

auto VmMapping::protect(VirtAddr base, usize size, MmuFlags mmuf) -> Status {
    m_canary.verify<Self>();
    Guard guard{get_lock()};

    if (!is_active()) {
        return Status::BadState;
    }

    auto const range = resolve_page_range(base, size);
    if (!range) {
        return Status::InvArgs;
    }
    auto const [aligned_base, aligned_size] = *range;
    if (!check_range(aligned_base, aligned_size)) {
        return Status::InvArgs;
    }

    if (!validate_mmuflags(mmuf)) {
        return Status::InvArgs;
    }

    if (is_sealed()) {
        return Status::AccessDenied;
    }

    return protect_locked(aligned_base, aligned_size, mmuf);
}

auto VmMapping::protect_locked(VirtAddr base, usize size, MmuFlags mmuf) -> Status {
    return with_object_locked([&]() -> Status {
        auto pending = m_protection_ranges.prepare_update(base, size, mmuf);
        if (pending.is_err()) {
            return pending.unwrap_err();
        }

        // Narrows entries to what |mmuf| allows; widening happens lazily on fault,
        // once the mapping proves the page may hold the permission.
        if (auto const status = m_aspace->arch_aspace().protect(base, size >> PAGE_SHIFT, mmuf);
            Status::Ok != status) {
            return status;
        }
        pending.unwrap().commit();
        return Status::Ok;
    });
}

auto VmMapping::range_change_locked_object(VmObject &object, usize const vmo_offset,
                                           usize const len, RangeOp const op,
                                           TlbShootdownBatch &batch) -> void {
    m_canary.verify<Self>();
    object.mappings_lock().assert_held();

    // The part of the range this mapping shows, in the object's bytes and then
    // as addresses. |len| may reach the end of the address space, so the end is
    // clamped rather than added.
    auto const end = vmo_offset + std::min(len, ~usize{0} - vmo_offset);
    auto const first = std::max(vmo_offset, m_vmo_ofs);
    auto const last = std::min(end, m_vmo_ofs + size());
    if (first >= last) {
        return;
    }
    m_range_change_gen.fetch_add(1, std::memory_order_relaxed);
    VirtAddr const va = base() + (first - m_vmo_ofs);
    usize const len_shown = last - first;
    auto &arch_aspace = m_aspace->arch_aspace();

    if (op == RangeOp::Unmap) {
        // The kernel's own mappings rely on their pages staying where they
        // are, and their objects are made Pinned: an operation that takes pages
        // out of an object refuses a pinned one before it gets here.
        DEBUG_ASSERT(m_aspace->is_user(), "unmapping pages under a kernel mapping of them");

        // The whole range at once: unmapping an absent entry is no error. An unmap
        // fails only on part of a 2 MiB leaf with no table set aside to split it into,
        // and a mapping of an object gets a leaf only in a user address space, which
        // sets one aside for every leaf (map_block_locked(),
        // PageTable::Flags::SplitsLargeLeaves).
        auto const status =
            arch_aspace.unmap(va, len_shown >> PAGE_SHIFT, UnmapOptions::None, nullptr, &batch);
        ASSERT(Status::Ok == status, "could not unmap pages leaving their object");
        return;
    }

    // Only what can be written is worth touching: a region without Write has
    // page table entries without it, since entries never have more than their
    // region. What is kept is Read and Execute, whatever the region has of them.
    constexpr auto KEEP = MmuFlags::PermMask & ~MmuFlags::Writable;
    auto enumerator = m_protection_ranges.make_enumerator(va, len_shown);
    while (auto [region_base, region_size, region_mmuf] = enumerator.next()) {
        if (!(region_mmuf & MmuFlags::Writable)) {
            continue;
        }
        auto const status =
            arch_aspace.protect(region_base, region_size >> PAGE_SHIFT, KEEP, &batch);
        ASSERT(Status::Ok == status,
               "could not take Write off a mapping of pages about to be shared");
    }
}

auto VmMapping::harvest_accessed_locked_object(VmObject &object, usize const vmo_offset,
                                               usize const len, AccessedVisitor const visit,
                                               void *const context, TlbShootdownBatch &batch)
    -> usize {
    m_canary.verify<Self>();
    object.mappings_lock().assert_held();
    if (!m_aspace->is_user()) {
        return 0;
    }

    auto const end = vmo_offset + std::min(len, ~usize{0} - vmo_offset);
    auto const first = std::max(vmo_offset, m_vmo_ofs);
    auto const last = std::min(end, m_vmo_ofs + size());
    if (first >= last) {
        return 0;
    }
    VirtAddr const va = base() + (first - m_vmo_ofs);
    usize const pages = (last - first) >> PAGE_SHIFT;
    if (pages == 0) {
        return 0;
    }

    constexpr auto ACTION = HarvestOptions::UpdateAge | HarvestOptions::ResetUnaccessed;
    usize cleared = 0;
    auto const status = m_aspace->arch_aspace().harvest_accessed(va, pages, ACTION, visit, context,
                                                                 &cleared, &batch);
    DEBUG_ASSERT(Status::Ok == status, "harvesting a mapping of '{}' failed: {}", m_aspace->name(),
                 to_string(status));
    return cleared;
}

auto VmMapping::trim_locked(VirtAddr const base, usize const size) -> Status {
    bool const keeps_front = base == this->base();
    DEBUG_ASSERT(check_range(base, size) && size < this->size() &&
                     (keeps_front || base + size == this->base() + this->size()),
                 "a trim keeps one end of the mapping");

    auto const gone = this->size() - size;
    auto const gone_base = keeps_front ? base + size : this->base();
    return with_object_locked([&]() -> Status {
        get_lock().assert_held();
        if (auto const status = m_aspace->arch_aspace().unmap(gone_base, gone >> PAGE_SHIFT,
                                                              UnmapOptions::None, nullptr);
            Status::Ok != status) {
            log::error("Failed to unmap range[{:X}, {:X})", gone_base, gone_base + gone);
            return status;
        }
        m_vmo_ofs += base - this->base();
        m_protection_ranges.narrow(base, size);
        narrow_locked(base, size);
        return Status::Ok;
    });
}

/// Everything that can run out of memory comes ahead of the page tables: the new
/// mapping, its record of permissions, and its place in the area's set. It is there
/// before this mapping has shrunk, which nobody sees under the lock.
auto VmMapping::split_locked(VirtAddr const hole, usize const hole_size) -> Status {
    auto const kept = hole - base();
    auto const behind = kept + hole_size;
    DEBUG_ASSERT(kept != 0 && behind < size(), "a hole has pages on both sides");

    auto const tail_base = hole + hole_size;
    auto const tail_size = size() - behind;
    auto ranges = m_protection_ranges.copy_window(tail_base, tail_size);
    if (ranges.is_err()) {
        return ranges.unwrap_err();
    }
    auto tail = ustl::Arc<Self>::adopt(VM_MAPPING_CACHE.get(
        ALLOC_KERNEL, m_parent, tail_base, tail_size, m_vmaf, m_vmo, m_vmo_ofs + behind, m_name));
    if (!tail) {
        return Status::OutOfMem;
    }
    tail->m_protection_ranges = std::move(ranges).unwrap();
    m_parent->get_lock().assert_held();
    if (auto const status = m_parent->link_child_locked(*tail); Status::Ok != status) {
        return status;
    }

    auto const status = with_object_locked([&]() -> Status {
        get_lock().assert_held();
        if (auto const unmapped = m_aspace->arch_aspace().unmap(hole, hole_size >> PAGE_SHIFT,
                                                                UnmapOptions::None, nullptr);
            Status::Ok != unmapped) {
            log::error("Failed to unmap range[{:X}, {:X})", hole, tail_base);
            return unmapped;
        }
        m_protection_ranges.narrow(base(), kept);
        narrow_locked(base(), kept);
        if (m_vmo) {
            m_vmo->mappings_lock().assert_held();
            m_vmo->add_mapping_locked(*tail);
        }
        tail->get_lock().assert_held();
        tail->set_state_locked(State::Active);
        return Status::Ok;
    });
    if (Status::Ok != status) {
        m_parent->unlink_child_locked(*tail);
    }
    return status;
}

/// Resolve one page fault falling inside this mapping.
///
/// Runs with the address space lock already held: VmAspace::page_fault_internal()
/// takes it around finding the mapping and this call, so that the mapping
/// cannot be torn down between the two. The object's own lock is taken below, inside
/// it, once the fault is known to need a page from a paged VMO.
auto VmMapping::page_fault(VmFault *vmf) -> ustl::Pair<Status, usize> {
    m_canary.verify<Self>();

    DEBUG_ASSERT(vmf, "the fault path used to pass a literal 0 in place of this");

    if (!is_active()) {
        return {Status::BadState, 0};
    }

    VirtAddr const va = ustl::round_down(vmf->va, PAGE_SIZE);
    if (!check_range(va, PAGE_SIZE)) {
        return {Status::InvArgs, 0};
    }

    // What this page may do, taken from the mapping's own record rather than
    // read back out of the page tables. m_protection_ranges is the single
    // writer of the flags, and flags_at() resolves single-regime mappings
    // inline without touching the tree.
    MmuFlags const mmuf = m_protection_ranges.flags_at(va);

    bool const will_write = !!(vmf->cause & VmFault::Cause::Write);
    if (will_write && !(mmuf & MmuFlags::Writable)) {
        return {Status::AccessDenied, 0};
    }

    // Checked before the page tables are asked, for the same reason the write
    // is: the answer has to be the same whether or not the page is present.
    // The present case is the one that matters. The spurious-fault shortcut
    // below compares only the entry against the region, and a fetch from an
    // NX page whose entry already matches its region -- a user stack --
    // passes that comparison, returns Ok, and the fetch retries into the same
    // fault for ever. The arch handler cannot refuse it instead: after a
    // protect() that added Executable, a fetch through a stale NX entry is
    // spurious, and only this region says which case it is. So an
    // instruction fetch requires Executable of the region ahead of any lookup.
    bool const will_execute = !!(vmf->cause & VmFault::Cause::Instruction);
    if (will_execute && !(mmuf & MmuFlags::Executable)) {
        return {Status::AccessDenied, 0};
    }

    auto &arch_aspace = m_aspace->arch_aspace();
    auto *const paged = m_vmo ? m_vmo->as_paged() : nullptr;
    bool const is_absent_fault = !!(vmf->cause & VmFault::Cause::Absent);

    auto needs = MmuFlags{};
    if (will_write) {
        needs |= MmuFlags::Writable;
    }
    if (will_execute) {
        needs |= MmuFlags::Executable;
    }

    // When the fault did not report an absent PTE (for example a write to a
    // read-only COW entry, an execute fault after protect(), or a physical VMO
    // fault), check the page table first to widen or dismiss without taking the
    // VMO lock. For an absent demand fault on a paged VMO, skip the upfront
    // query altogether and let map(..., ErrorIfExisting) detect the rare race
    // with another CPU or a stale TLB entry.
    if (!is_absent_fault || paged == nullptr) {
        PhysAddr existing{};
        MmuFlags existing_mmuf{};
        if (Status::Ok == arch_aspace.query(va, &existing, &existing_mmuf)) {
            if (!(needs & ~existing_mmuf)) {
                arch_aspace.invalidate_local(va);
                return {Status::Ok, 0};
            }
            if (!m_vmo) {
                // A reservation: only the entry says how its memory is cached.
                return remap_locked(va, existing, mmuf | (existing_mmuf & MmuFlags::Discache));
            }
            return widen_present_locked(vmf, va, existing, mmuf, will_write);
        }
    }

    // Only a paged VMO has pages to demand. populate_physical() installs a physical
    // VMO's entire window when the mapping is created, because there is no
    // later moment at which a physical page could arrive -- so a fault on one
    // is not a missing page, it is an access that should not have happened.
    if (paged == nullptr) {
        return {Status::NotSupported, 0};
    }

    // The object's lock, inside the address space lock the caller holds. The
    // page tree is guarded by this lock alone, and a fault used to walk and
    // insert into it without it -- so two address spaces faulting on one VMO,
    // or a fault racing a write() to it, wrote the tree concurrently. Held up
    // to the page table entry, so the page cannot be decommitted between
    // being found and being mapped.
    Guard guard{paged->lock(), paged->lock_order()};

    // Bounded forward fault-around window (64 KiB aligned, matching one
    // VmPageList chunk and always staying inside a single 2 MiB level-1 PT).
    // Only already-resident pages with identical permissions and writability
    // are prefaulted alongside |va|; holes and page-source misses are never
    // allocated or waited on ahead of use.
    constexpr usize FAULT_AROUND_PAGES = 16;
    constexpr usize FAULT_AROUND_BYTES = FAULT_AROUND_PAGES * PAGE_SIZE;

    auto const vmo_offset = m_vmo_ofs + (va - base());
    auto const mapping_end = base() + size();
    auto const window_end =
        std::min(ustl::round_up(va + PAGE_SIZE, FAULT_AROUND_BYTES), mapping_end);
    auto cursor_bytes = PAGE_SIZE;
    if (window_end > va + PAGE_SIZE) {
        auto enumerator = m_protection_ranges.make_enumerator(va, window_end - va);
        if (auto const region = enumerator.next(); region && region.mmuf == mmuf) {
            auto const clamped_end = std::min(window_end, region.base + region.size);
            auto const vmo_size = paged->size();
            if (vmo_offset < vmo_size) {
                auto const avail_vmo = ustl::round_down(vmo_size - vmo_offset, PAGE_SIZE);
                if (avail_vmo >= PAGE_SIZE) {
                    cursor_bytes = std::min<usize>(clamped_end - va, avail_vmo);
                }
            }
        }
    }

    auto cursor = paged->lookup_cursor_locked(vmo_offset, cursor_bytes);
    if (!cursor) {
        return {cursor.unwrap_err(), 0};
    }
    // The hardware retries the access through the entry made here, whose
    // accessed bit records it. A fault the kernel raised for a copy marks the
    // page as well: twice costs nothing.
    if (!(vmf->cause & VmFault::Cause::Software)) {
        cursor->disable_mark_accessed();
    }

    auto page = cursor->require_page(will_write, vmf->num_pages, &vmf->page_request);
    if (!page) {
        // ShouldWait for a VMO with a page source: the page is asked for and
        // not there yet. It goes back up as it is, and page_fault_internal()
        // lets go of this lock and the address space's, waits on the request in
        // |vmf| and comes back. An anonymous VMO never answers it: "nothing
        // here" is a page allocated on the spot.
        return {page.unwrap_err(), 0};
    }

    // The whole 2 MiB around the page as one leaf, when the page is part of a
    // block and everything else allows one: the 511 faults after this one do
    // not happen, and the TLB holds one entry for all of them.
    if (auto const mapped = map_block_locked(*paged, ustl::round_down(va, LARGE_LEAF), mmuf)) {
        return *mapped;
    }

    // A page that is not the node's to write -- content on loan from an
    // ancestor, or the shared zero page -- is mapped without Write even in a
    // mapping that allows it. The mapping's own permission stays as it is; only
    // the entry lacks Write, so a write to the page faults again, asks for a page
    // of its own, and gets the copy (widen_present_locked()). Mapped with Write,
    // the first write would go through to every node that shares the page.
    auto page_mmuf = mmuf;
    if (!page->writable) {
        page_mmuf &= ~MmuFlags::Writable;
    }
    auto const entry_flags = effective_mmu_flags(*paged, page_mmuf);

    std::array<PhysAddr, FAULT_AROUND_PAGES> pas{};
    pas[0] = frame_to_phys(page->page);
    usize batch_count = 1;
    if (cursor_bytes > PAGE_SIZE && page->page != get_zero_page()) {
        // Neighbor pages prefaulted ahead of access must never bump aging
        // queues on a software fault; hardware Accessed bits track actual use.
        cursor->disable_mark_accessed();
        batch_count +=
            cursor->maybe_pages_matching(&pas[1], FAULT_AROUND_PAGES - 1, page->writable);
    }

    usize nr_mapped = 0;
    Status status = Status::Ok;
    if (batch_count == 1) {
        status = arch_aspace.map(va, pas[0], 1, entry_flags,
                                 ArchMapOptions::ErrorIfExisting | ArchMapOptions::UndoOnFailure,
                                 &nr_mapped);
    } else {
        // ErrorIfExisting | KeepOnFailure maps |va| and consecutive absent
        // neighbors in one PT lock hold, stopping cleanly before any already
        // mapped neighbor. nr_mapped > 0 proves |va| itself was mapped;
        // nr_mapped == 0 means |va| itself raced with an existing entry.
        status = arch_aspace.map_bulk(
            va, pas.data(), batch_count, entry_flags,
            ArchMapOptions::ErrorIfExisting | ArchMapOptions::KeepOnFailure, &nr_mapped);
    }
    if (Status::Ok == status || (Status::AlreadyExists == status && nr_mapped > 0)) {
        return {Status::Ok, nr_mapped};
    }
    if (Status::AlreadyExists != status) {
        return {status, 0};
    }

    // Another CPU installed an entry at |va| while we held the shared aspace
    // lock, or a stale TLB raised a spurious absent fault on a present entry.
    // Query once on this cold path and either dismiss or widen in place.
    PhysAddr existing{};
    MmuFlags existing_mmuf{};
    if (Status::Ok != arch_aspace.query(va, &existing, &existing_mmuf)) {
        return {Status::Ok, 0};
    }
    if (!(needs & ~existing_mmuf)) {
        arch_aspace.invalidate_local(va);
        return {Status::Ok, 0};
    }
    if (will_write) {
        return remap_locked(va, frame_to_phys(page->page), entry_flags);
    }
    auto const widened_mmuf = (mmuf & ~MmuFlags::Writable) | (existing_mmuf & MmuFlags::Writable);
    return remap_locked(va, existing, effective_mmu_flags(*paged, widened_mmuf));
}

/// Gives an entry that is present a permission an access needs and it lacks.
///
/// The only place a permission is ever added to an entry: protection narrows
/// and this widens, and it does so by mapping the page again, so that the frame
/// is named and whoever names it has shown the entry may have the permission.
/// For a write to a paged object that is `require_owned_page()`: the page the
/// writer gets is its own, a copy of the shared one or the shared one itself
/// when the writer was the last to see it, and mapped with Write. The frame
/// may be the one already mapped or another; either way the entry is replaced.
/// An access that needs only Execute keeps the entry's frame and whatever Write
/// it has, since it proves nothing about the page being the writer's.
///
/// Overwrites the entry in place under the page table's lock, avoiding any
/// intermediate unmapped gap for concurrent readers. When the physical frame
/// changes (copy-on-write to a fresh page), every active CPU drops the old
/// read-only translation before the VMO lock is released; when the frame is
/// unchanged and permissions only widen, only the faulting CPU's local TLB is
/// flushed and any peer holding a narrower entry faults at most once to
/// refresh locally.
auto VmMapping::widen_present_locked(VmFault *vmf, VirtAddr va, PhysAddr existing, MmuFlags mmuf,
                                     bool will_write) -> ustl::Pair<Status, usize> {
    auto pa = existing;
    auto new_mmuf = mmuf;
    if (auto *const paged = m_vmo->as_paged()) {
        // Same lock, same order as the demand path: the object's, inside the
        // address space's.
        Guard guard{paged->lock(), paged->lock_order()};
        if (will_write) {
            auto cursor = paged->lookup_cursor_locked(m_vmo_ofs + (va - base()), PAGE_SIZE);
            if (!cursor) {
                return {cursor.unwrap_err(), 0};
            }
            // As the demand path: the entry records a hardware access.
            if (!(vmf->cause & VmFault::Cause::Software)) {
                cursor->disable_mark_accessed();
            }
            auto page = cursor->require_owned_page(1, &vmf->page_request);
            if (!page) {
                return {page.unwrap_err(), 0};
            }
            pa = frame_to_phys(page->page);
        } else {
            // |existing| was read before this lock was taken, and a frame leaves
            // the object only under it, after every entry for it is unmapped;
            // Write is taken off entries the same way (a clone's
            // range_change_locked()). So the entry is read again now that the
            // lock is held. One that is gone, or names another frame, is not the
            // one this fault saw: the access retries, and finds what is there now.
            // Mapping |existing| again would map a frame the object no longer has.
            PhysAddr now{};
            MmuFlags now_mmuf{};
            if (Status::Ok != m_aspace->arch_aspace().query(va, &now, &now_mmuf) ||
                now != existing) {
                return {Status::Ok, 0};
            }
            // Nothing was shown about the page: it keeps the Write it has.
            new_mmuf = (mmuf & ~MmuFlags::Writable) | (now_mmuf & MmuFlags::Writable);
        }

        // Inside the object's lock, so the page cannot be taken from the object
        // between being chosen and being mapped.
        return remap_locked(va, pa, effective_mmu_flags(*paged, new_mmuf));
    }

    // A physical object has no copy-on-write: the frame is the mapping's, and
    // the region says what it may have. Under a shared aspace lock, two CPUs
    // widening the same physical page concurrently both overwrite the leaf with
    // the same frame and permissions under the PT spin lock.
    return remap_locked(va, pa, effective_mmu_flags(*m_vmo, new_mmuf));
}

/// Everything a 2 MiB leaf needs, cheapest first:
///
///  - a user address space: only its page table sets a table aside for each
///    leaf and splits leaves when part of one changes; the kernel's never
///    does, so a leaf there could never be changed in part;
///  - the window inside this mapping, and one protection over all of it, the
///    one the caller has for the page it is mapping: a leaf has one set of
///    permissions;
///  - the window's entry empty in the page table: no leaf, no table (a split
///    leaves one behind for good);
///  - the 512 pages the object shows there one block (VmObjectPaged::
///    find_block_locked()): one frame and the 511 after it, 2 MiB aligned, all
///    held by one node. That says too whether the leaf may have Write.
///
/// The map can still end in small entries -- when no table can be set aside
/// for the leaf -- and then it maps all 512, which is as correct and only
/// costs more entries. Nothing here needs a TLB invalidation: the entries are
/// new.
auto VmMapping::map_block_locked(VmObjectPaged &vmo, VirtAddr const window, MmuFlags const mmuf)
    -> ustl::Option<ustl::Pair<Status, usize>> {
    if (!m_aspace->is_user()) {
        return ustl::NONE;
    }
    if (!ustl::is_aligned(window, LARGE_LEAF) || window < base() || size() < LARGE_LEAF ||
        window - base() > size() - LARGE_LEAF) {
        return ustl::NONE;
    }
    auto enumerator = m_protection_ranges.make_enumerator(window, LARGE_LEAF);
    auto const region = enumerator.next();
    if (!region || region.size != LARGE_LEAF || region.mmuf != mmuf) {
        return ustl::NONE;
    }

    vmo.lock().assert_held();
    auto const block = vmo.find_block_locked(m_vmo_ofs + (window - base()));
    if (!block) {
        return ustl::NONE;
    }

    auto &arch_aspace = m_aspace->arch_aspace();
    if (!arch_aspace.large_leaf_slot_empty(window)) {
        return ustl::NONE;
    }

    auto leaf_mmuf = mmuf;
    if (!block->writable) {
        leaf_mmuf &= ~MmuFlags::Writable;
    }
    usize nr_mapped = 0;
    auto const status = arch_aspace.map(
        window, block->base, LARGE_LEAF / PAGE_SIZE, effective_mmu_flags(vmo, leaf_mmuf),
        ArchMapOptions::ErrorIfExisting | ArchMapOptions::UndoOnFailure, &nr_mapped);
    if (Status::AlreadyExists == status) {
        return ustl::NONE;
    }
    return ustl::some(ustl::Pair<Status, usize>{status, nr_mapped});
}

auto VmMapping::remap_locked(VirtAddr const va, PhysAddr const pa, MmuFlags const flags)
    -> ustl::Pair<Status, usize> {
    if (auto const status = m_aspace->arch_aspace().remap(va, pa, flags); Status::Ok != status) {
        return {status, 0};
    }
    return {Status::Ok, 1};
}

INIT_CODE
auto init_vm_mapping_cache() -> void {
    if (Status::Ok != VM_MAPPING_CACHE.init("vm-mapping-cache", MemCache::Options::Folio)) {
        panic("Failed to create object cache for VmMapping");
    }
    log::trace("VmMappingCache has been created");
}
// Heap, not PlatformEarly: this creates a MemCache, so it needs the object
// caches to be up.
GKTL_INIT_HOOK(VmMappingCacheInit, init_vm_mapping_cache, gktl::InitLevel::Heap);

} // namespace ours::mm
