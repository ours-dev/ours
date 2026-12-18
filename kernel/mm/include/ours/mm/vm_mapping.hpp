/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_MAPPING_HPP
#define OURS_MM_VM_MAPPING_HPP 1

#include <ours/mm/protection_ranges.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_area_or_mapping.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/status.hpp>

#include <gktl/canary.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/limits.hpp>
#include <ustl/rc.hpp>
#include <ustl/result.hpp>
#include <ustl/util/pair.hpp>

namespace ours::mm {
class TlbShootdownBatch;
template <typename T>
class ObjectCache;

/// A range of virtual address space mapped to a window of a VMO. Created by VmArea out of a mapping
/// request.
class VmMapping final: public VmAreaOrMapping {
    using Base = VmAreaOrMapping;
    using Self = VmMapping;

  public:
    /// Creates a mapping backed by |vmo| and links it into |parent| and |vmo|.
    static auto create(VmArea *, VirtAddr, usize, VmaFlags, ustl::Arc<VmObject>, usize, MmuFlags,
                       char const *, ustl::Arc<Self> *) -> Status;

    /// Creates a reserved mapping with no backing VMO (m_vmo == nullptr), for
    /// pre-mapped kernel address ranges claimed by VmArea::reserve().
    static auto create_reserved(VmArea *, VirtAddr, usize, VmaFlags, MmuFlags, char const *,
                                ustl::Arc<Self> *) -> Status;

    /// [base, base + size) is an absolute address range, as throughout VmArea. Installs page-table
    /// entries in this active mapping: Resident uses existing pages, Commit obtains owned pages for
    /// the whole range. Only these two modes are accepted.
    auto map(VirtAddr base, usize size, MapOptions mode) -> Status;

    auto protect(VirtAddr base, usize size, MmuFlags) -> Status;

    auto unmap(VirtAddr base, usize, UnmapOptions) -> Status;

    /// Return the final mapping status and how many pages mapped.
    TA_REQUIRES_SHARED(get_lock())
    auto page_fault(VmFault *vmf) -> ustl::Pair<Status, usize>;

    /// The object this mapping shows, or empty once the mapping is destroyed.
    /// Acquires the address space lock in shared mode so it cannot race
    /// destroy()'s release of m_vmo. Callers already holding the lock use
    /// vmo_locked().
    [[nodiscard]]
    auto vmo() const -> ustl::Arc<VmObject>;

    /// The object this mapping shows, for callers already holding get_lock().
    [[nodiscard]]
    TA_REQUIRES_SHARED(get_lock()) auto vmo_locked() const -> ustl::Arc<VmObject>;

    [[nodiscard]]
    auto vmo_offset() const -> usize {
        return m_vmo_ofs;
    }

    /// Calls |visit|(base, size, mmuf) for each protection range of this
    /// mapping, in address order; together they tile it, and a range with no
    /// permission is one that was unmapped. Under the aspace lock, which
    /// every writer of the ranges holds.
    template <typename Visitor>
    TA_REQUIRES_SHARED(get_lock())
    auto for_each_protection_range_locked(Visitor &&visit) -> void {
        auto enumerator = m_protection_ranges.make_enumerator(base(), size());
        while (auto const range = enumerator.next()) {
            visit(range.base, range.size, range.mmuf);
        }
    }

  private:
    friend class ObjectCache<VmMapping>;
    friend class VmArea;
    friend class VmObject;

    VmMapping(VmArea *, VirtAddr, usize, VmaFlags, ustl::Arc<VmObject>, usize, char const *);
    ~VmMapping() override = default;

    static auto create_common(VmArea *, VirtAddr, usize, VmaFlags, ustl::Arc<VmObject>, usize,
                              MmuFlags, char const *, ustl::Arc<Self> *) -> Status;

    /// Under the address space lock map() holds.
    TA_REQUIRES(get_lock())
    auto map_paged(VmObjectPaged *vmo, VirtAddr base, usize size, MapOptions options) -> Status;

    /// A physical object's pages are always there, so there is nothing to
    /// choose.
    auto map_physical(VmObjectPhysical *vmo, VirtAddr base, usize size) -> Status;

    /// Tear the pages of [base, base + size) down, assuming the aspace lock is
    /// already held.
    TA_REQUIRES(get_lock())
    auto unmap_locked(VirtAddr base, usize size, UnmapOptions options) -> Status;

    /// Rewrites the flags of [base, base + size), assuming the aspace lock is already held and the
    /// range was validated against this mapping. Split out like unmap_locked(): the address space's
    /// lock is single and not recursive, so a VmArea holding it while descending its children
    /// cannot call the public protect().
    TA_REQUIRES(get_lock())
    auto protect_locked(VirtAddr base, usize size, MmuFlags mmuf) -> Status;

    /// Applies |op| to the page tables of the part of this mapping that shows [vmo_offset,
    /// vmo_offset + len) of its object; see VmObject::range_change_locked(). Called with the
    /// object's lock held and without the address space's. Only the page tables change; the record
    /// of what the mapping allows keeps what it had, because the mapping still allows it: what
    /// changed is that an access now faults, and the page is copied, taken or found anew first.
    ///
    /// Safe without the address space's lock for three reasons: the mapping is on the object's
    /// list, which it leaves under the object's lock before it is destroyed, so it cannot be gone;
    /// its base, size and offset in the object never change after it is made; and the record it
    /// reads is written only under the object's lock as well (protect_locked(), unmap_locked()).
    /// The page table takes its own lock. A failure would leave a shared page writable, or an entry
    /// to a frame the object no longer has, and cannot be undone, so it stops the kernel.
    auto range_change_locked_object(VmObject &object, usize vmo_offset, usize len, RangeOp op,
                                    TlbShootdownBatch &batch) -> void;

    /// Harvests hardware accessed bits in the portion of this user mapping that
    /// shows [vmo_offset, vmo_offset + len) of |object|, under |object|'s lock
    /// and without the address space's lock, recording any invalidated window
    /// into |batch|.
    auto harvest_accessed_locked_object(VmObject &object, usize vmo_offset, usize len,
                                        AccessedVisitor visit, void *context,
                                        TlbShootdownBatch &batch) -> usize;

    /// Gives a present entry a permission an access needs and it lacks; see the
    /// definition. Part of page_fault(), split out for its length.
    TA_REQUIRES_SHARED(get_lock())
    auto widen_present_locked(VmFault *vmf, VirtAddr va, PhysAddr existing, MmuFlags mmuf,
                              bool will_write) -> ustl::Pair<Status, usize>;

    /// Replaces the entry at |va| in place with one for |pa| and |mmuf|.
    TA_REQUIRES_SHARED(get_lock())
    auto remap_locked(VirtAddr va, PhysAddr pa, MmuFlags mmuf) -> ustl::Pair<Status, usize>;

    /// Maps the 2 MiB of addresses at |window| as one leaf over a block of
    /// |vmo|'s pages, when everything allows one; see the definition. None when
    /// something does not, and the caller maps page by page as before; the
    /// status of the map otherwise, with the pages it mapped. |vmo|'s lock is
    /// held, |mmuf| is what this mapping allows at |window|.
    TA_REQUIRES_SHARED(get_lock())
    auto map_block_locked(VmObjectPaged &vmo, VirtAddr window, MmuFlags mmuf)
        -> ustl::Option<ustl::Pair<Status, usize>>;

    TA_REQUIRES(get_lock())
    auto activate() -> Status;
    TA_REQUIRES(get_lock())
    auto destroy() -> Status override;

    ustl::Arc<VmObject> m_vmo TA_GUARDED(get_lock());
    usize m_vmo_ofs;
    ProtectionRanges m_protection_ranges;
    ustl::collections::intrusive::ListMemberHook<> m_list_hook;
    USTL_DECLARE_HOOK_OPTION(Self, m_list_hook, VmoListOption);

  public:
    USTL_DECLARE_LIST(VmMapping, List, VmMapping::VmoListOption);
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_MAPPING_HPP
