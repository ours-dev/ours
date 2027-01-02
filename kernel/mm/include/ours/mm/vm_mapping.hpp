/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_MAPPING_HPP
#define OURS_MM_VM_MAPPING_HPP 1

#include <ours/mm/protection_ranges.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_area_or_mapping.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/status.hpp>

#include <atomic>

#include <gktl/canary.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/limits.hpp>
#include <ustl/rc.hpp>
#include <ustl/result.hpp>
#include <ustl/util/pair.hpp>

namespace ours::mm {
class TlbShootdownBatch;
class MultiPageRequest;
template <typename T>
class ObjectCache;

/// A range of virtual addresses that shows a window of a VMO. VmArea makes one out
/// of a mapping request, shrinks it when part of its range is unmapped and splits it
/// in two when that part has pages on both sides.
///
/// The mapping says what an access may do, and the object how its memory is cached
/// (VmObject::cache_policy()). An entry in the page tables carries both.
class VmMapping final: public VmAreaOrMapping {
    using Base = VmAreaOrMapping;
    using Self = VmMapping;

  public:
    /// Rewrites the protection of [base, base + size), an absolute range that lies
    /// inside this mapping.
    ///
    /// Returns:
    ///   - BadState unless the mapping is active, AccessDenied when it is sealed.
    ///   - InvArgs for a range outside it or a protection it may not have.
    ///   - OutOfMem when there is no memory to record it.
    auto protect(VirtAddr base, usize size, MmuFlags) -> Status;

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

    /// The offset in the object of this mapping's first byte. It moves with base()
    /// when the front of the mapping is unmapped.
    [[nodiscard]]
    TA_REQUIRES_SHARED(get_lock()) auto vmo_offset() const -> usize {
        return m_vmo_ofs;
    }

    /// Calls |visit|(base, size, mmuf) for each protection range of this
    /// mapping, in address order; together they tile it. Under the aspace lock,
    /// which every writer of the ranges holds.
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
    friend class RetiredMappings;

    VmMapping(VmArea *, VirtAddr, usize, VmaFlags, ustl::Arc<VmObject>, usize, char const *);
    ~VmMapping() override = default;

    /// Creates a mapping of |vmo| in |state| and links it into |parent| and |vmo|.
    /// Without an object it is a reservation: a range the boot path mapped before
    /// there were mappings (VmArea::reserve()).
    ///
    /// Returns:
    ///   - OutOfMem, and nothing linked.
    static auto create(VmArea *, VirtAddr, usize, VmaFlags, ustl::Arc<VmObject>, usize, MmuFlags,
                       State, char const *, ustl::Arc<Self> *) -> Status;

    /// What an entry for a page of |object| carries when the mapping allows
    /// |access| to it. Every entry is made with it, so that no change of protection
    /// can lose how the memory is cached.
    static auto effective_mmu_flags(VmObject const &object, MmuFlags access) -> MmuFlags;

    /// Puts the pages of the whole range in, for a mapping that is Publishing:
    /// those |vmo| has (Resident), or all of them, waiting for a page source where
    /// one has to supply them (Commit). A physical object's are always there. Runs
    /// without the lock of the address space, whose users it would hold up.
    ///
    /// Returns:
    ///   - BadState when the address space was torn down meanwhile.
    ///   - What a page could not be had for, or the wait for it ended with. Entries
    ///     made before that stay, for destroy() to take.
    auto populate(VmObject &vmo, MmuFlags access, MapOptions mode) -> Status;

    auto populate_physical(VmObjectPhysical &vmo, MmuFlags access) -> Status;
    auto populate_resident(VmObjectPaged &vmo, MmuFlags access) -> Status;

    /// One pass of a Commit, from |done| bytes into the mapping, which it moves on.
    /// |gen| tracks range-change invalidations across ShouldWait so any eviction, unmap
    /// or clone that touched the mapping while sleeping causes [0, done) to be re-verified.
    /// ShouldWait asks the caller to wait on |request| and come back.
    auto commit_pages(VmObjectPaged &vmo, MmuFlags access, MultiPageRequest &request, usize &done,
                      u64 &gen) -> Status;

    /// Runs |op| with the locks of the object this mapping shows: its pages' and
    /// its list of mappings'. Whatever changes the mapping's range, offset,
    /// permissions or state does so here. An operation on the pages clears entries
    /// first and invalidates TLBs later, all under the pages' lock, so a change
    /// that did not wait for it could return while a CPU still uses an old entry.
    template <typename Op>
    TA_REQUIRES(get_lock())
    auto with_object_locked(Op &&op) -> decltype(auto);

    /// Makes a mapping that is Publishing visible to everyone.
    TA_REQUIRES(get_lock())
    auto publish_locked() -> void;

    /// Unmaps everything outside [base, base + size), a part at one end of this
    /// mapping, and shrinks to it. The caller has the VmaSet refreshed.
    TA_REQUIRES(get_lock())
    auto trim_locked(VirtAddr base, usize size) -> Status;

    /// Unmaps [base, base + size), which has pages of this mapping on both sides.
    /// This mapping keeps the ones before it, and a new one in the same area takes
    /// the ones behind. The caller has the VmaSet refreshed.
    ///
    /// Returns:
    ///   - OutOfMem, with nothing changed.
    TA_REQUIRES(get_lock())
    auto split_locked(VirtAddr base, usize size) -> Status;

    /// Rewrites the flags of [base, base + size), assuming the aspace lock is already held and the
    /// range was validated against this mapping. The address space's
    /// lock is single and not recursive, so a VmArea holding it while descending its children
    /// cannot call the public protect().
    TA_REQUIRES(get_lock())
    auto protect_locked(VirtAddr base, usize size, MmuFlags mmuf) -> Status;

    /// Applies |op| to the page tables of the part of this mapping that shows [vmo_offset,
    /// vmo_offset + len) of its object; see VmObject::range_change(). Called with the
    /// object's locks held and without the address space's. Only the page tables change; the record
    /// of what the mapping allows keeps what it had, because the mapping still allows it: what
    /// changed is that an access now faults, and the page is copied, taken or found anew first.
    ///
    /// Safe without the address space's lock: the mapping is on the object's list, and it leaves
    /// the list, moves its range and rewrites its record only under the object's locks as well
    /// (with_object_locked()).
    /// The page table takes its own lock. A failure would leave a shared page writable, or an entry
    /// to a frame the object no longer has, and cannot be undone, so it stops the kernel.
    auto range_change_locked_object(VmObject &object, usize vmo_offset, usize len, RangeOp op,
                                    TlbShootdownBatch &batch) -> void;

    /// Harvests hardware accessed bits in the portion of this user mapping that
    /// shows [vmo_offset, vmo_offset + len) of |object|, under |object|'s locks
    /// and without the address space's lock, recording any invalidated window
    /// into |batch|.
    auto harvest_accessed_locked_object(VmObject &object, usize vmo_offset, usize len,
                                        AccessedVisitor visit, void *context,
                                        TlbShootdownBatch &batch) -> usize;

    /// Gives a present entry of a mapping with an object a permission an access
    /// needs and it lacks; see the definition. Part of page_fault(), split out for its length.
    TA_REQUIRES_SHARED(get_lock())
    auto widen_present_locked(VmFault *vmf, VirtAddr va, PhysAddr existing, MmuFlags mmuf,
                              bool will_write) -> ustl::Pair<Status, usize>;

    /// Replaces the entry at |va| in place with one for |pa| that carries |flags|,
    /// the cache attribute among them (effective_mmu_flags()).
    TA_REQUIRES_SHARED(get_lock())
    auto remap_locked(VirtAddr va, PhysAddr pa, MmuFlags flags) -> ustl::Pair<Status, usize>;

    /// Maps the 2 MiB of addresses at |window| as one leaf over a block of
    /// |vmo|'s pages, when everything allows one; see the definition. None when
    /// something does not, and the caller maps page by page as before; the
    /// status of the map otherwise, with the pages it mapped. |vmo|'s lock is
    /// held, |mmuf| is what this mapping allows at |window|. The mapping holds still:
    /// under the lock of the address space, or because it is Publishing.
    auto map_block_locked(VmObjectPaged &vmo, VirtAddr window, MmuFlags mmuf)
        -> ustl::Option<ustl::Pair<Status, usize>>;

    TA_REQUIRES(get_lock())
    auto link_locked(State state) -> Status;
    TA_REQUIRES(get_lock())
    auto destroy(RetiredMappings &retired) -> Status override;

    ustl::Arc<VmObject> m_vmo TA_GUARDED(get_lock());

    /// The object of a mapping that was destroyed, which RetiredMappings lets go of.
    ustl::Arc<VmObject> m_retired_vmo;

    /// Both written under the address space's lock and the object's, and read under
    /// either.
    usize m_vmo_ofs;
    ProtectionRanges m_protection_ranges;

    /// Bumped whenever range_change_locked_object() unmaps or removes write on an
    /// overlapping range, so commit_pages() detects changes across a ShouldWait sleep.
    std::atomic<u64> m_range_change_gen{0};

    /// On the object's list of mappings, and on a RetiredMappings after that.
    ustl::collections::intrusive::ListMemberHook<> m_list_hook;
    USTL_DECLARE_HOOK_OPTION(Self, m_list_hook, VmoListOption);

  public:
    USTL_DECLARE_LIST(VmMapping, List, VmMapping::VmoListOption);
};

/// The mappings one operation on an address space destroys, kept until its lock has
/// been let go of: the last reference to an object may go with a mapping, and freeing
/// the object's pages is no work to do with every fault of the address space waiting.
/// Declared ahead of the guard of that lock.
class RetiredMappings final {
  public:
    RetiredMappings() = default;
    RetiredMappings(RetiredMappings const &) = delete;
    auto operator=(RetiredMappings const &) -> RetiredMappings & = delete;
    ~RetiredMappings();

    /// Takes |mapping|, which is on no list, and a reference to it.
    auto add(VmMapping &mapping) -> void;

  private:
    VmMapping::List m_mappings;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_MAPPING_HPP
