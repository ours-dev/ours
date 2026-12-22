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

/// Gathers pages to map at consecutive addresses with one set of permissions,
/// and maps them with one map_bulk() call per batch.
/// The caller commits its final batch on success. On early return, staged
/// addresses can be discarded because they hold no references or PTEs.
template <usize MaxNumPages>
class MappingCoalescer {
  public:
    MappingCoalescer(VmMapping *mapping, VirtAddr base, MmuFlags mmuf)
        // Initializer order follows the member declaration order below.
        : m_mapping(mapping), m_va(base), m_nr_pages(0), m_mmuf(mmuf) {}

    /// Both are [[nodiscard]]: a dropped status here is invisible at run time
    /// -- the batch is silently not mapped, and the mapping object is handed
    /// back looking successful. That is exactly how it used to fail.
    [[nodiscard]]
    auto append(PhysAddr phys) -> Status;

    [[nodiscard]]
    auto commit() -> Status;

    /// The permissions of the pages appended from here on. The batch must be
    /// empty, since it maps with one set of permissions: a run of pages whose
    /// permissions change is committed at the change and continues at the next
    /// address with the new ones.
    auto set_flags(MmuFlags mmuf) -> void {
        DEBUG_ASSERT(m_nr_pages == 0);
        m_mmuf = mmuf;
    }

    /// Where the next page appended goes, when the pages between were mapped
    /// some other way -- a block as one leaf. The batch must be empty, since
    /// its pages are contiguous from where it started.
    auto skip_to(VirtAddr const va) -> void {
        DEBUG_ASSERT(m_nr_pages == 0);
        m_va = va;
    }

  private:
    VmMapping *m_mapping;
    VirtAddr m_va;
    PhysAddr m_pa[MaxNumPages];
    usize m_nr_pages;
    MmuFlags m_mmuf;
};

template <usize MaxNumPages>
FORCE_INLINE
auto MappingCoalescer<MaxNumPages>::append(PhysAddr phys) -> Status {
    m_pa[m_nr_pages++] = phys;
    if (m_nr_pages == MaxNumPages) {
        return commit();
    }
    return Status::Ok;
}

template <usize MaxNumPages>
FORCE_INLINE
auto MappingCoalescer<MaxNumPages>::commit() -> Status {
    if (!m_nr_pages) {
        return Status::Ok;
    }

    // An entry already there is an error: a batch goes where nothing is
    // mapped yet. A failure part way is undone, so the batch is mapped whole
    // or not at all.
    auto const status = m_mapping->aspace()->arch_aspace().map_bulk(
        m_va, m_pa, m_nr_pages, m_mmuf,
        ArchMapOptions::ErrorIfExisting | ArchMapOptions::UndoOnFailure, nullptr);
    if (Status::Ok != status) {
        log::error("Failed to map {} pages at {}", m_nr_pages, m_va);
    }

    m_va += m_nr_pages * PAGE_SIZE;
    m_nr_pages = 0;

    // The status the caller acts on. Returning Ok here regardless -- which is
    // what this did -- left map_paged()/map_physical() reporting success for a
    // mapping that was never installed, so the VMM handed out a VmMapping with
    // no page tables behind it and the failure only ever showed up as a log
    // line.
    return status;
}

VmMapping::VmMapping(VmArea *parent, VirtAddr base, usize size, VmaFlags vmaf,
                     ustl::Arc<VmObject> vmo, usize vmo_off, const char *name)
    : Base(gktl::magic<Self>(), base, size, vmaf | VmaFlags::Mapping, parent,
           parent->aspace().as_ptr_mut(), name)
    // Initializer order follows the member declaration order in the header.
    , m_vmo(ustl::move(vmo))
    , m_vmo_ofs(vmo_off)
    , m_protection_ranges() {}

/// Out of line: the copy retains the object, which needs its whole type, and
/// vm_object.hpp includes this header rather than the other way round.
auto VmMapping::vmo() const -> ustl::Arc<VmObject> {
    SharedGuard guard{get_lock()};
    return m_vmo;
}

auto VmMapping::vmo_locked() const -> ustl::Arc<VmObject> {
    return m_vmo;
}

auto VmMapping::create_common(VmArea *parent, VirtAddr base, usize size, VmaFlags vmaf,
                              ustl::Arc<VmObject> vmo, usize vmo_off, MmuFlags mmuf,
                              char const *name, ustl::Arc<Self> *out) -> Status {
    auto mapping = VM_MAPPING_CACHE.get(ALLOC_KERNEL, parent, base, size, vmaf, ustl::move(vmo),
                                        vmo_off, name);
    if (!mapping) {
        return Status::OutOfMem;
    }
    auto status = mapping->m_protection_ranges.init(base, size, mmuf);
    if (Status::Ok != status) {
        VM_MAPPING_CACHE.put(mapping);
        return status;
    }
    // Created under the parent area's lock, which is the new mapping's too.
    mapping->get_lock().assert_held();
    if (status = mapping->activate(); Status::Ok != status) {
        VM_MAPPING_CACHE.put(mapping);
        return status;
    }

    *out = ustl::Arc<Self>::adopt(mapping);
    return Status::Ok;
}

auto VmMapping::create(VmArea *parent, VirtAddr base, usize size, VmaFlags vmaf,
                       ustl::Arc<VmObject> vmo, usize vmo_off, MmuFlags mmuf, char const *name,
                       ustl::Arc<Self> *out) -> Status {
    if (!vmo) {
        return Status::InvArgs;
    }
    return create_common(parent, base, size, vmaf, ustl::move(vmo), vmo_off, mmuf, name, out);
}

auto VmMapping::create_reserved(VmArea *parent, VirtAddr base, usize size, VmaFlags vmaf,
                                MmuFlags mmuf, char const *name, ustl::Arc<Self> *out) -> Status {
    return create_common(parent, base, size, vmaf, ustl::Arc<VmObject>{}, 0, mmuf, name, out);
}

auto VmMapping::activate() -> Status {
    m_canary.verify<Self>();

    m_parent->get_lock().assert_held();
    if (auto const status = m_parent->link_child_locked(*this); Status::Ok != status) {
        return status;
    }

    // Reserved mappings have no backing VMO and therefore no VMO mapping list
    // to join.
    if (m_vmo) {
        Guard guard{m_vmo->lock(), m_vmo->lock_order()};
        m_vmo->add_mapping(*this);
    }
    mark_active();

    return Status::Ok;
}

auto VmMapping::destroy() -> Status {
    m_canary.verify<Self>();

    // Once only. Everything below undoes something activate() did exactly
    // once, so a second pass would remove an already unlinked node.
    if (!is_active()) {
        return Status::BadState;
    }

    m_aspace->get_lock().assert_held();
    m_aspace->on_mapping_destroyed_locked(*this);

    // Take the mapping out of the page tables first, but do not let a failure
    // here abandon the bookkeeping below. This used to return early, which left
    // the mapping linked into its VMO's mapping list and its parent's subvma
    // set; the last Arc then dropped, ~VmMapping ran on a still-linked node,
    // and ustl's intrusive hook trapped on it. A failed unmap is worth
    // reporting, but a destroyed object left on two live lists is a corrupt
    // list, which is strictly worse.
    auto const status = m_aspace->arch_aspace().unmap(m_base, m_size >> PAGE_SHIFT, {}, nullptr);
    if (Status::Ok != status) {
        log::trace("Failed to destroy Mapping with unmapping {} pages at {}", m_size >> PAGE_SHIFT,
                   m_base);
    }

    // And let go of the VMO. The mapping object can outlive its destruction
    // -- anyone holding an Arc to it keeps it -- and while it kept m_vmo, it
    // kept every page of the object too: a destroyed mapping of a program's
    // image pinned the image. A mapping that maps nothing has no business
    // with a VMO.
    if (m_vmo) {
        {
            Guard guard{m_vmo->lock(), m_vmo->lock_order()};
            m_vmo->remove_mapping(*this);
        }
        m_vmo = {};
    }
    // Unlinking cannot fail: VmAreaOrMapping::destroy() answers only Ok.
    auto _ = Base::destroy();

    // Reported rather than swallowed: the caller learns the page tables may
    // still hold something, while the object itself is safely unregistered.
    return status;
}

FORCE_INLINE
auto VmMapping::map_paged(VmObjectPaged *vmo, VirtAddr base, usize size, MapOptions options)
    -> Status {
    m_canary.verify<Self>();

    DEBUG_ASSERT(ustl::is_aligned(base, PAGE_SIZE));
    DEBUG_ASSERT(ustl::is_aligned(size, PAGE_SIZE));

    bool const commit = options == MapOptions::Commit;
    constexpr static auto MAX_BATCH_PAGES = 32;

    // The cursor is positioned in the VMO's own byte space, not in the address
    // space: |base| is an absolute virtual address, and the offset of that
    // address inside the object is m_vmo_ofs plus its distance from the
    // mapping's own base. Handing |base| straight through -- which is what
    // this did -- worked only because the cursor threw its offset away; now
    // that it keeps one, an absolute kernel address would key the page store
    // at something like index 0xFFFFFF88_00000 and no two mappings of one VMO
    // would ever agree on a slot. map_physical() already converts the same way
    // (`base - m_base`) before calling lookup_contiguous().
    //
    // The object's lock is held from the cursor to the last page table entry,
    // inside the address space lock map() holds: a page found here must still
    // belong to the object when it is mapped. See VmObjectPaged::lock().
    Guard guard{vmo->lock(), vmo->lock_order()};
    auto cursor = vmo->lookup_cursor_locked(m_vmo_ofs + (base - m_base), size);
    if (!cursor) {
        return cursor.unwrap_err();
    }
    // Mapped ahead of use: a page that is then used is used through the entry
    // made here, whose accessed bit records it.
    cursor->disable_mark_accessed();

    auto enumerator = m_protection_ranges.make_enumerator(base, size);
    // P0963R3: decomposing in the condition binds the region's fields straight
    // through, so the loop no longer opens by dereferencing an Option just to
    // give them names.
    while (auto [region_base, region_size, mmuf] = enumerator.next()) {
        // Zero-permission regions represent unmapped holes inside this mapping;
        // never commit pages or install entries into them.
        if (!(mmuf & MmuFlags::PermMask)) {
            cursor->skip(region_size);
            continue;
        }
        if (!commit) {
            // Resident-only mapping: fetch consecutive runs of already-resident
            // pages directly from the cursor (amortizing VmPageList chunk walks)
            // and skip empty gaps in O(log chunks) for standalone VMOs.
            std::array<PhysAddr, MAX_BATCH_PAGES> batch_pa{};
            auto &arch_aspace = m_aspace->arch_aspace();
            for (usize i = 0; i < region_size;) {
                auto const va = region_base + i;
                if (ustl::is_aligned(va, LARGE_LEAF) && region_size - i >= LARGE_LEAF) {
                    if (auto const mapped = map_block_locked(*vmo, va, mmuf)) {
                        if (Status::Ok != mapped->first) {
                            return mapped->first;
                        }
                        cursor->skip(LARGE_LEAF);
                        i += LARGE_LEAF;
                        continue;
                    }
                }

                // Stop at the next 2 MiB boundary when this region reaches one
                // so aligned 2 MiB blocks still map as large leaves.
                auto step_bytes = region_size - i;
                auto const next_large = ustl::round_up(va + PAGE_SIZE, LARGE_LEAF);
                if (next_large > va && next_large < region_base + region_size) {
                    step_bytes = std::min<usize>(step_bytes, next_large - va);
                }
                auto const max_pages = std::min<usize>(MAX_BATCH_PAGES, step_bytes >> PAGE_SHIFT);

                auto const run = cursor->maybe_pages(batch_pa.data(), max_pages);
                if (run.count == 0) {
                    auto const skipped = cursor->skip_absent(step_bytes);
                    i += skipped;
                    continue;
                }

                auto page_mmuf = mmuf;
                if (!run.writable) {
                    page_mmuf &= ~MmuFlags::Writable;
                }
                if (auto const status = arch_aspace.map_bulk(
                        va, batch_pa.data(), run.count, page_mmuf,
                        ArchMapOptions::ErrorIfExisting | ArchMapOptions::UndoOnFailure, nullptr);
                    Status::Ok != status) {
                    log::error("Failed to map {} pages at {}", run.count, va);
                    return status;
                }
                i += run.count * PAGE_SIZE;
            }
            continue;
        }

        MappingCoalescer<MAX_BATCH_PAGES> coalescer(this, region_base, mmuf);
        MultiPageRequest page_request;
        auto batch_mmuf = mmuf;
        for (usize i = 0; i < region_size; i += PAGE_SIZE) {
            auto owned = cursor->require_owned_page(1, &page_request);
            if (!owned) {
                return owned.unwrap_err();
            }

            // A block of the object's pages at a 2 MiB boundary, with the whole
            // of its 2 MiB in this region, goes in as one leaf. The batch so far
            // goes first, so that the coalescer can go on after the block.
            auto const va = region_base + i;
            if (ustl::is_aligned(va, LARGE_LEAF) && region_size - i >= LARGE_LEAF) {
                if (auto const status = coalescer.commit(); Status::Ok != status) {
                    return status;
                }
                if (auto const mapped = map_block_locked(*vmo, va, mmuf)) {
                    if (Status::Ok != mapped->first) {
                        return mapped->first;
                    }
                    coalescer.skip_to(va + LARGE_LEAF);
                    cursor->skip(LARGE_LEAF - PAGE_SIZE);
                    i += LARGE_LEAF - PAGE_SIZE;
                    continue;
                }
            }

            auto page_mmuf = mmuf;
            if (!owned->writable) {
                page_mmuf &= ~MmuFlags::Writable;
            }
            if (page_mmuf != batch_mmuf) {
                if (auto const status = coalescer.commit(); Status::Ok != status) {
                    return status;
                }
                coalescer.set_flags(page_mmuf);
                batch_mmuf = page_mmuf;
            }

            if (auto const status = coalescer.append(frame_to_phys(owned->page));
                Status::Ok != status) {
                return status;
            }
        }
        if (auto const status = coalescer.commit(); Status::Ok != status) {
            return status;
        }
    }

    return Status::Ok;
}

FORCE_INLINE
auto VmMapping::map_physical(VmObjectPhysical *vmo, VirtAddr base, usize size) -> Status {
    m_canary.verify<Self>();

    DEBUG_ASSERT(vmo);
    // In the object's bytes, as map_paged() converts: the mapping may start
    // anywhere in the object, and |base| is an address. This passed
    // `base - m_base` alone, so a mapping at any object offset but 0 mapped
    // the object's first bytes instead.
    auto const first_offset = m_vmo_ofs + (base - m_base);

    // The whole range is checked before any page is installed, so a mapping
    // that does not fit the object fails whole instead of part way.
    if (size == 0) {
        return Status::InvArgs;
    }
    if (first_offset > vmo->size() || size > vmo->size() - first_offset) {
        return Status::OutOfRange;
    }

    constexpr static auto MAX_BATCH_PAGES = 32;

    auto enumerator = m_protection_ranges.make_enumerator(base, size);
    while (auto [region_base, region_size, mmuf] = enumerator.next()) {
        if (!(mmuf & MmuFlags::PermMask)) {
            continue;
        }
        // Each page asks the object where it is, since the pages of a
        // window of several runs are not one stretch of memory. The
        // coalescer counts addresses from |region_base|, so the offsets are
        // counted from the same place: every region after the first starts
        // further on.
        auto const region_offset = first_offset + (region_base - base);
        MappingCoalescer<MAX_BATCH_PAGES> coalescer(this, region_base, mmuf);
        for (usize offset = 0; offset < region_size; offset += PAGE_SIZE) {
            auto const where = vmo->locate(region_offset + offset);
            DEBUG_ASSERT(where, "page at offset {} of a physical VMO is outside it",
                         region_offset + offset);
            if (auto const appended = coalescer.append(where->phys); Status::Ok != appended) {
                return appended;
            }
        }

        if (auto const committed = coalescer.commit(); Status::Ok != committed) {
            return committed;
        }
    }

    return Status::Ok;
}

/// Do check arguments and dispatch the request to correct sub-routine for different VmObjects.
auto VmMapping::map(VirtAddr base, usize size, MapOptions const mode) -> Status {
    m_canary.verify<Self>();

    if (mode != MapOptions::Resident && mode != MapOptions::Commit) {
        return Status::InvArgs;
    }

    // The address space lock, as protect() and unmap() take it. Without it a
    // map() raced them over the page tables and m_protection_ranges, and a
    // destroy() between the is_active() check below and the mapping itself
    // left pages installed in a range that belonged to nobody. It also puts
    // map_paged() in the lock order the fault path uses: this lock, then the
    // object's.
    Guard guard{get_lock()};

    // A destroyed mapping has no VMO any more (destroy() lets it go), and
    // nothing to map into: its range belongs to nobody now.
    if (!is_active()) {
        return Status::BadState;
    }
    if (!m_vmo) {
        return Status::NotSupported;
    }

    auto const range = resolve_page_range(base, size);
    if (!range) {
        return Status::InvArgs;
    }
    auto const [aligned_base, aligned_size] = *range;
    if (!check_range(aligned_base, aligned_size)) {
        return Status::InvArgs;
    }

    if (auto paged = as<VmObjectPaged>(m_vmo.as_ptr_mut())) {
        return map_paged(paged, aligned_base, aligned_size, mode);
    } else if (auto physical = as<VmObjectPhysical>(m_vmo.as_ptr_mut())) {
        return map_physical(physical, aligned_base, aligned_size);
    }

    return Status::Ok;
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
    // When backed by a VMO, hold its lock across both ProtectionRanges and the
    // page-table update so range_change_locked_object() (which reads
    // m_protection_ranges under the VMO lock) cannot race this change.
    auto const apply = [&]() -> Status {
        auto pending = m_protection_ranges.prepare_update(base, size, mmuf);
        if (pending.is_err()) {
            return pending.unwrap_err();
        }

        auto &arch_aspace = m_aspace->arch_aspace();
        auto status = Status::Ok;
        if (!(mmuf & MmuFlags::PermMask)) {
            status = arch_aspace.unmap(base, size >> PAGE_SHIFT, UnmapOptions::None, nullptr);
        } else {
            // Narrows entries to what |mmuf| allows; widening happens lazily on
            // fault once the mapping proves the page may hold the permission.
            status = arch_aspace.protect(base, size >> PAGE_SHIFT, mmuf);
        }
        if (Status::Ok != status) {
            return status;
        }

        pending.unwrap().commit();
        return Status::Ok;
    };

    if (m_vmo) {
        Guard guard{m_vmo->lock(), m_vmo->lock_order()};
        return apply();
    }
    return apply();
}

auto VmMapping::range_change_locked_object(VmObject &object, usize const vmo_offset,
                                           usize const len, RangeOp const op,
                                           TlbShootdownBatch &batch) -> void {
    m_canary.verify<Self>();
    object.lock().assert_held();

    // The part of the range this mapping shows, in the object's bytes and then
    // as addresses. |len| may reach the end of the address space, so the end is
    // clamped rather than added.
    auto const end = vmo_offset + std::min(len, ~usize{0} - vmo_offset);
    auto const first = std::max(vmo_offset, m_vmo_ofs);
    auto const last = std::min(end, m_vmo_ofs + m_size);
    if (first >= last) {
        return;
    }
    VirtAddr const base = m_base + (first - m_vmo_ofs);
    usize const size = last - first;
    auto &arch_aspace = m_aspace->arch_aspace();

    if (op == RangeOp::Unmap) {
        // The kernel's own mappings rely on their pages staying where they
        // are, and their objects are made Pinned: an operation that takes pages
        // out of an object refuses a pinned one before it gets here.
        DEBUG_ASSERT(m_aspace->is_user(), "unmapping pages under a kernel mapping of them");

        // The whole range at once, whatever each region allows: a region with
        // no permission has no entries, and unmapping an absent entry is no
        // error. An unmap fails only on part of a 2 MiB leaf with no table set
        // aside to split it into, and a mapping of an object gets a leaf only
        // in a user address space, which sets one aside for every leaf
        // (map_block_locked(), PageTable::Flags::SplitsLargeLeaves).
        auto const status =
            arch_aspace.unmap(base, size >> PAGE_SHIFT, UnmapOptions::None, nullptr, &batch);
        ASSERT(Status::Ok == status, "could not unmap pages leaving their object");
        return;
    }

    // Only what can be written is worth touching: a region without Write has
    // page table entries without it, since entries never have more than their
    // region. What is kept is Read and Execute, whatever the region has of them.
    constexpr auto KEEP = MmuFlags::PermMask & ~MmuFlags::Writable;
    auto enumerator = m_protection_ranges.make_enumerator(base, size);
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
    object.lock().assert_held();
    if (!m_aspace->is_user()) {
        return 0;
    }

    auto const end = vmo_offset + std::min(len, ~usize{0} - vmo_offset);
    auto const first = std::max(vmo_offset, m_vmo_ofs);
    auto const last = std::min(end, m_vmo_ofs + m_size);
    if (first >= last) {
        return 0;
    }
    VirtAddr const base = m_base + (first - m_vmo_ofs);
    usize const pages = (last - first) >> PAGE_SHIFT;
    if (pages == 0) {
        return 0;
    }

    constexpr auto ACTION = HarvestOptions::UpdateAge | HarvestOptions::ResetUnaccessed;
    usize cleared = 0;
    auto const status = m_aspace->arch_aspace().harvest_accessed(base, pages, ACTION, visit,
                                                                 context, &cleared, &batch);
    DEBUG_ASSERT(Status::Ok == status, "harvesting a mapping of '{}' failed: {}", m_aspace->name(),
                 to_string(status));
    return cleared;
}

auto VmMapping::unmap(VirtAddr base, usize size, UnmapOptions options) -> Status {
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

    if (is_sealed()) {
        return Status::AccessDenied;
    }

    return unmap_locked(aligned_base, aligned_size, options);
}

auto VmMapping::unmap_locked(VirtAddr base, usize size, UnmapOptions options) -> Status {
    // Allocate protection boundaries before removing any PTE. Once the
    // translations are gone, publishing the hole is infallible, and an early
    // error automatically coalesces away the prepared splits via ~PendingUpdate.
    auto const apply = [&]() -> Status {
        auto pending = m_protection_ranges.prepare_update(base, size, MmuFlags{});
        if (pending.is_err()) {
            return pending.unwrap_err();
        }

        auto &arch_aspace = m_aspace->arch_aspace();
        if (auto const status = arch_aspace.unmap(base, size >> PAGE_SHIFT, options, nullptr);
            Status::Ok != status) {
            log::error("Failed to unmap range[{:X}, {:X})", base, base + size);
            return status;
        }

        pending.unwrap().commit();
        return Status::Ok;
    };

    if (m_vmo) {
        Guard guard{m_vmo->lock(), m_vmo->lock_order()};
        return apply();
    }
    return apply();
}

/// Resolve one page fault falling inside this mapping.
///
/// Runs with the address space lock already held: VmAspace::page_fault_internal()
/// takes it around finding the mapping and this call, so that the mapping
/// cannot be torn down between the two. Hence no Guard on that lock here --
/// the same division unmap_locked() and protect_locked() already sit on,
/// except that there the public half exists to take the lock, and here the
/// only caller is the fault path. The object's own lock is taken below, inside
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

    // A region with no permission at all is how unmap() and protect() spell
    // "nothing is mapped here any more". Faulting a page back in would quietly
    // undo them, so this is a refusal, not a miss.
    if (!(mmuf & MmuFlags::PermMask)) {
        return {Status::AccessDenied, 0};
    }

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
    auto *const paged = as<VmObjectPaged>(m_vmo.as_ptr_mut());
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
            return widen_present_locked(vmf, va, existing, mmuf, will_write);
        }
    }

    // Only a paged VMO has pages to demand. map_physical() installs a physical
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

    auto const vmo_offset = m_vmo_ofs + (va - m_base);
    auto const mapping_end = m_base + m_size;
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
        status = arch_aspace.map(va, pas[0], 1, page_mmuf,
                                 ArchMapOptions::ErrorIfExisting | ArchMapOptions::UndoOnFailure,
                                 &nr_mapped);
    } else {
        // ErrorIfExisting | KeepOnFailure maps |va| and consecutive absent
        // neighbors in one PT lock hold, stopping cleanly before any already
        // mapped neighbor. nr_mapped > 0 proves |va| itself was mapped;
        // nr_mapped == 0 means |va| itself raced with an existing entry.
        status = arch_aspace.map_bulk(
            va, pas.data(), batch_count, page_mmuf,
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
        return remap_locked(va, frame_to_phys(page->page), page_mmuf);
    }
    auto const widened_mmuf = (mmuf & ~MmuFlags::Writable) | (existing_mmuf & MmuFlags::Writable);
    return remap_locked(va, existing, widened_mmuf);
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
    if (auto *paged = as<VmObjectPaged>(m_vmo.as_ptr_mut())) {
        // Same lock, same order as the demand path: the object's, inside the
        // address space's.
        Guard guard{paged->lock(), paged->lock_order()};
        if (will_write) {
            auto cursor = paged->lookup_cursor_locked(m_vmo_ofs + (va - m_base), PAGE_SIZE);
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
        return remap_locked(va, pa, new_mmuf);
    }

    // A physical object has no copy-on-write: the frame is the mapping's, and
    // the region says what it may have. Under a shared aspace lock, two CPUs
    // widening the same physical page concurrently both overwrite the leaf with
    // the same frame and permissions under the PT spin lock.
    return remap_locked(va, pa, new_mmuf);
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
    if (!ustl::is_aligned(window, LARGE_LEAF) || window < m_base || m_size < LARGE_LEAF ||
        window - m_base > m_size - LARGE_LEAF) {
        return ustl::NONE;
    }
    auto enumerator = m_protection_ranges.make_enumerator(window, LARGE_LEAF);
    auto const region = enumerator.next();
    if (!region || region.size != LARGE_LEAF || region.mmuf != mmuf) {
        return ustl::NONE;
    }

    vmo.lock().assert_held();
    auto const block = vmo.find_block_locked(m_vmo_ofs + (window - m_base));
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
        window, block->base, LARGE_LEAF / PAGE_SIZE, leaf_mmuf,
        ArchMapOptions::ErrorIfExisting | ArchMapOptions::UndoOnFailure, &nr_mapped);
    if (Status::AlreadyExists == status) {
        return ustl::NONE;
    }
    return ustl::some(ustl::Pair<Status, usize>{status, nr_mapped});
}

auto VmMapping::remap_locked(VirtAddr va, PhysAddr pa, MmuFlags mmuf) -> ustl::Pair<Status, usize> {
    if (auto const status = m_aspace->arch_aspace().remap(va, pa, mmuf); Status::Ok != status) {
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
