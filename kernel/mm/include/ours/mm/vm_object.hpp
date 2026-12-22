/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_OBJECT_HPP
#define OURS_MM_VM_OBJECT_HPP

#include <ours/lockdep.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/status.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/syscall.hpp>

#include <atomic>

#include <gktl/canary.hpp>
#include <gktl/range.hpp>
#include <ktl/name.hpp>
#include <lockdep/lock_class.hpp>
#include <user_copy/user_copy.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/option.hpp>

namespace ours::mm {
class TlbShootdownBatch;

class VmObject: public ustl::RefCounted<VmObject, ustl::sync::ThreadSafePolicy> {
    using Self = VmObject;

  public:
    /// Which concrete VmObject this is, for the downcast in `as<Derived>()`. Plain values, separate
    /// from the canary: a canary is only worth having if it is compared against something the
    /// object could not have produced by accident, and a type tag is not a corruption sentinel. See
    /// the constructor.
    enum class Type : u8 {
        Paged,
        Physical,
    };

    enum class Flags : u8 {
        /// Can not be swaped out.
        Pinned = 0_bit,

        /// Never pre-commit pages, only when the page access fault occurs.
        Lazy = 1_bit,

        ///
        Resizable = 2_bit,

        /// A paged VMO whose holes are filled a 2 MiB block at a time where one fits, so its
        /// mappings can use 2 MiB leaves (decision D2 of .agents/tasks/archive/2610/large-pages:
        /// kernel-internal, not offered to programs). See VmCowPages::Flags::LargeBlocks.
        LargePages = 3_bit,

        /// A physical VMO whose mappings are cached. Without it the memory is a device's and maps
        /// uncached. The creator says which, because only it knows what the memory is: the object
        /// does not look, and a window that is cached while another view of the same frame is not
        /// is a conflict the CPU does not define.
        Cached = 4_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

    /// Commit the given range [offset, offset + size) by materializing backing
    /// pages. Use pin_range() when physical residency must also be pinned.
    virtual auto commit_range(usize offset, usize size) -> Status {
        return Status::Unimplemented;
    }

    /// Gives back the pages of [offset, offset + size): the range reads zero
    /// afterwards, and a write to it allocates again. Whether or not the range
    /// was mapped, no mapping keeps an entry for a page that has gone.
    ///
    /// OutOfRange for a range not inside the object; Ok for an empty one;
    /// InvArgs unless both ends are page aligned. NotSupported for an object
    /// that has no pages of its own to give back (the default), and for a
    /// paged one that is a clone, whose holes read what is above them, or has
    /// a page source. BadState for a range with a pinned page.
    virtual auto decommit(usize offset, usize size) -> Status {
        return Status::NotSupported;
    }

    /// Makes [offset, offset + size) read zero, as writing zeros would, without
    /// committing a page to hold them. Any byte range. A clone made before
    /// keeps reading what it read, and a pinned page keeps its frame.
    ///
    /// OutOfRange for a range not inside the object; Ok for an empty one.
    /// NotSupported for an object with a page source, and for one that has no
    /// pages of its own (the default). OutOfMem may leave a prefix zeroed;
    /// calling again is safe.
    virtual auto zero(usize offset, usize size) -> Status {
        return Status::NotSupported;
    }

    /// Makes the object |size| bytes long, which must be a whole number of
    /// pages. Growing gives it a tail that reads zero; shrinking gives back the
    /// pages of the tail, takes every entry that maps it, and leaves a mapping
    /// that reached into it with nothing there: a fault in the tail is
    /// OutOfRange. What the tail held does not come back when the object grows
    /// again.
    ///
    /// NotSupported for an object that was not made Resizable (the default for
    /// every kind). OutOfRange past the largest size an object can have;
    /// InvArgs for a size off a page. BadState when a page of a tail that is
    /// being cut is pinned, and nothing is freed then.
    virtual auto resize(usize size) -> Status {
        return Status::NotSupported;
    }

    /// The physical address of the first byte of [offset, offset + size), when
    /// every page of the range is there and the pages follow one another in
    /// physical memory: one run, which a device can be given as a single
    /// address. Looking is not using: nothing is committed to make the answer.
    /// Not empty (InvArgs), and page aligned for a paged object; within the
    /// object (OutOfRange); a page that is not committed, or a gap between two
    /// frames, BadState.
    virtual auto lookup_contiguous(usize offset, usize size, PhysAddr *out) -> Status {
        return Status::NotSupported;
    }

    /// Commits [offset, offset + size) and pins it: the pages stay in the frames
    /// they are in, and in this object, until the pin is undone with
    /// unpin_range(), whatever else happens to the object, so that a device
    /// that was given their addresses finds its data where it left it. Page
    /// aligned and not empty (InvArgs); within the object (OutOfRange).
    /// Counted: a range pinned twice is unpinned twice.
    ///
    /// NotSupported for an object whose pages are not the kernel's to hold.
    virtual auto pin_range(usize offset, usize size) -> Status {
        return Status::NotSupported;
    }

    /// Undoes one pin_range() of exactly the pages of [offset, offset + size).
    /// BadState, and nothing changed, if any page of it holds no pin.
    virtual auto unpin_range(usize offset, usize size) -> Status {
        return Status::NotSupported;
    }

    /// Takes the slots of [offset, offset + size) out of this object into
    /// |pages|, in order -- its pages, its zero markers, and a gap for each
    /// page it has nothing at -- and unmaps them from every mapping first.
    /// What the object has there afterwards is nothing. |pages| has to be a
    /// fresh list of exactly size / PAGE_SIZE slots. See VmPageSpliceList.
    virtual auto take_pages(usize offset, usize size, VmPageSpliceList *pages) -> Status {
        return Status::Unsupported;
    }

    enum class SupplyOptions : u8 {
        /// Overwrite those pages which already exists.
        TransferData = 0_bit,

        /// If the range already exists, release the pages supplied.
        AutoRelease = 1_bit,

        Default = AutoRelease,
    };
    /// Using enum bitflags for the extension in future.
    USTL_ENABLE_INNER_ENUM_BITMASK(SupplyOptions);

    /// Stops this object's pages coming from its page source: the waiters on
    /// pages not supplied fail, and so does every later fault on one. What was
    /// supplied stays. Nothing for an object with no source.
    virtual auto detach_source() -> void {}

    /// The owner id of the provider behind this object's page source, none
    /// for an object with no source: how a pager tells that a VMO is one it
    /// made (PageProvider::owner_id()).
    [[nodiscard]]
    virtual auto source_owner_id() const -> ustl::Option<u64> {
        return ustl::NONE;
    }

    /// Puts the slots of |pages|, in order, at [offset, offset + size) of an
    /// object whose content comes from a page source: what the source's
    /// provider answers a request with. |pages| has to be unread and exactly
    /// size / PAGE_SIZE slots long.
    virtual auto supply_pages(usize offset, usize size, VmPageSpliceList *pages,
                              SupplyOptions = SupplyOptions::Default) -> Status {
        return Status::Unsupported;
    }

    /// Copies |size| bytes starting at byte |offset| of this object into the
    /// kernel buffer |outbuf|.
    ///
    /// Kernel buffers only: the copy runs under the object's lock and must not
    /// fault. A user buffer goes through read_user(). A range that does not lie
    /// wholly inside the object is OutOfRange and nothing is copied.
    virtual auto read(void *outbuf, usize offset, usize size) -> Status {
        return Status::Unsupported;
    }

    /// Copies |size| bytes from the kernel buffer |inbuf| into this object,
    /// starting at byte |offset|. The same rules as read().
    virtual auto write(void const *inbuf, usize offset, usize size) -> Status {
        return Status::Unsupported;
    }

    /// Stores |value| at |offset| as one aligned 8-byte store.
    ///
    /// write() copies a byte at a time, and a sequence word published for
    /// another CPU to load has to change in one store: a torn word can look
    /// even while the other words do not agree. |offset| not a multiple of 8
    /// is InvArgs. Unsupported for an object that is not paged.
    virtual auto store_u64(usize offset, u64 value) -> Status {
        return Status::Unsupported;
    }

    /// Copies |size| bytes starting at byte |offset| of this object straight
    /// into the user buffer |out|, with no kernel buffer in between.
    ///
    /// The copy runs under the object's lock, so a page fault on the user side
    /// is captured rather than resolved in place, and the lock is dropped to
    /// resolve it; see VmObjectPaged::copy_page_by_page(). InvArgs when some page of
    /// the user buffer cannot be made present, OutOfRange as read() has it.
    /// The user bytes before a failure may have been written.
    ///
    /// Unsupported by default, which is where a physical VMO stays.
    virtual auto read_user(user_copy::UserOutPtr<u8> out, usize offset, usize size) -> Status {
        return Status::Unsupported;
    }

    /// Copies |size| bytes from the user buffer |in| straight into this object,
    /// starting at byte |offset|. The same rules as read_user().
    virtual auto write_user(user_copy::UserInPtr<u8 const> in, usize offset, usize size) -> Status {
        return Status::Unsupported;
    }

    /// The object's size in bytes, which is the bound read(), write() and
    /// commit_range() check a range against.
    [[nodiscard]]
    virtual auto size() const -> usize = 0;

    virtual auto dirty_pages(usize offset, usize size) -> Status {
        return Status::Unimplemented;
    }

    virtual auto write_back_preamble(usize offset, usize size) -> Status {
        return Status::Unimplemented;
    }

    virtual auto write_back_postamble(usize offset, usize size) -> Status {
        return Status::Unimplemented;
    }

    FORCE_INLINE
    auto set_name(char const *name) -> void {
        // set() refuses only a null name, which it records as empty; a long
        // one is cut short, and a name is only ever read in dumps.
        auto _ = m_name.set(name);
    }

    /// The name into |out|, NUL-terminated; empty when it has none.
    FORCE_INLINE
    auto get_name(char *out, usize len) const -> void {
        m_name.get(out, len);
    }

    FORCE_INLINE
    auto type() const -> Type {
        return m_type;
    }

    /// Object-level view flags (Resizable, Cached). Storage residency
    /// and block-granularity properties live on the backing VmCowPages and are
    /// queried through is_pinned() and uses_large_pages().
    [[nodiscard]]
    FORCE_INLINE
    auto flags() const -> Flags {
        return m_flags;
    }

    /// Whether a mapping of this object is cached. Only a physical VMO is ever asked: the pages of a
    /// paged one are the kernel's own and always cached.
    [[nodiscard]]
    auto is_cached() const -> bool {
        return !!(m_flags & Flags::Cached);
    }

    /// Whether backing allocations attempt 2 MiB contiguous blocks.
    [[nodiscard]]
    virtual auto uses_large_pages() const -> bool {
        return false;
    }

    /// Whether backing pages are permanently resident and pinned.
    [[nodiscard]]
    virtual auto is_pinned() const -> bool {
        return false;
    }

    /// The koid of the VMO object that wraps this one for userspace, or 0
    /// while none does: how a process's maps name the VMO behind a mapping.
    /// Written once, by set_user_id(), before the wrapper's first handle
    /// exists; relaxed, since a reader reaches the object only through a
    /// mapping made after that, under locks that order the two.
    [[nodiscard]]
    FORCE_INLINE
    auto user_id() const -> u64 {
        return m_user_id.load(std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto set_user_id(u64 const user_id) -> void {
        m_user_id.store(user_id, std::memory_order_relaxed);
    }

    /// How many pages of [offset, offset + len) this object holds itself now:
    /// not the pages it would read from a parent it was cloned from, nor
    /// those no one has written. Takes the object's lock, so a caller may
    /// hold an address space's lock (the documented order) but not this one.
    /// None for an object without pages of its own.
    [[nodiscard]]
    virtual auto committed_pages(usize offset, usize len) -> usize {
        return 0;
    }

    /// The object's lock: over its pages (a paged VMO's page tree) and over the
    /// list of mappings of it. One lock for both, because an operation that
    /// changes pages -- a decommit, say -- has to reach every mapping of them
    /// while no page and no mapping can change under it.
    ///
    /// Taken inside an address space's lock, never the other way round:
    /// VmMapping::page_fault(), map_paged(), activate() and destroy() all run
    /// with the aspace lock held and take this one inside it, and
    /// VmObjectPaged::copy_page_by_page() lets go of this one before it
    /// resolves a user fault.
    ///
    /// The mutex is not the object's own. A paged VMO's is its VmCowPages's,
    /// shared with every object over the same pages (a slice and its parent);
    /// a physical VMO, which has no pages to share, keeps one of its own. The
    /// derived class says which by handing it to the constructor.
    TA_RETURN_CAPABILITY(m_lock) FORCE_INLINE auto lock() const -> lockdep::Lock<sync::Mutex> & {
        return m_lock;
    }

    /// The order every guard of lock() names: a paged object's lock is one of a
    /// tree's, and others of the tree are taken while it is held.
    [[nodiscard]]
    FORCE_INLINE
    auto lock_order() const -> LockOrder {
        return m_lock_order;
    }

    /// Makes |change| to the page tables of every mapping of
    /// [offset, offset + len) of this object -- offsets in this object's own
    /// bytes -- and leaves each mapping's record of what it allows alone, so
    /// that the next access to the page faults and is resolved instead of being
    /// refused.
    ///
    /// For an operation that is about to make pages shared (the clone takes
    /// Write: a page that another node is about to see must not be writable
    /// through a mapping that will not know), or take them out of the object
    /// (take_pages() unmaps them: an entry left behind would reach a frame the
    /// object no longer has). Held under the object's lock and not the address
    /// space's, which is what the mappings' records are written under
    /// (VmMapping::protect_locked()) so that this can read them.
    TA_REQUIRES(m_lock)
    auto range_change_locked(usize offset, usize len, RangeOp op) -> void;

    TA_REQUIRES(m_lock)
    auto range_change_locked(usize offset, usize len, RangeOp op, TlbShootdownBatch &batch) -> void;

    /// Harvests hardware accessed bits across every user mapping showing
    /// [offset, offset + len) of this object, recording affected virtual ranges
    /// into |batch|.
    TA_REQUIRES(m_lock)
    auto harvest_mappings_locked(usize offset, usize len, AccessedVisitor visit, void *context,
                                 TlbShootdownBatch &batch) -> usize;

    /// Whether at least one live VmMapping currently maps this object.
    [[nodiscard]]
    TA_REQUIRES(m_lock) FORCE_INLINE auto has_mappings_locked() const -> bool {
        return !m_mappings.empty();
    }

  protected:
    friend class VmMapping;

    // RefCounted<VmObject,...>::destroy() calls ~VmObject() through the base class on the final
    // release(); the destructor is protected, so the call needs this friend.
    friend class ustl::RefCounted<VmObject, ustl::sync::ThreadSafePolicy>;

    /// `magic` is the derived class's own `gktl::magic<Derived>()`, passed in because only the
    /// derived constructor knows what it is being built as and the canary has to hold that from the
    /// start (the same shape as `VmAreaOrMapping`). `lock` is the mutex lock() will answer (see
    /// there); it must outlive this object, which it does by being the derived class's to keep.
    VmObject(u32 magic, Type type, Flags vmof, lockdep::Lock<sync::Mutex> &lock,
             LockOrder lock_order);

    ~VmObject() override = default;
    USTL_NO_MOVEABLE_AND_COPYABLE(VmObject);

    /// Under the object's lock, because the mappings of one object can belong
    /// to different address spaces: each of those holds only its own aspace
    /// lock, and two of them adding a mapping of this object at once would
    /// otherwise write this list concurrently.
    TA_REQUIRES(m_lock)
    FORCE_INLINE
    auto add_mapping(VmMapping &mapping) -> void {
        m_mappings.push_back(mapping);
    }

    TA_REQUIRES(m_lock)
    FORCE_INLINE
    auto remove_mapping(VmMapping &mapping) -> void {
        auto _ = m_mappings.erase(m_mappings.iterator_to(mapping));
    }

    gktl::Canary m_canary;
    lockdep::Lock<sync::Mutex> &m_lock;
    LockOrder const m_lock_order;

  private:
    Type const m_type;
    Flags m_flags;
    VmMapping::List m_mappings TA_GUARDED(m_lock);
    ktl::Name<MAX_NAME_LEN> m_name;
    std::atomic<u64> m_user_id{0};
};

using VmoFlags = VmObject::Flags;

template <typename Derived>
FORCE_INLINE
constexpr auto as(VmObject *vmo) -> Derived * {
    using ustl::traits::IsSameV;

    if (!vmo) {
        return nullptr;
    }
    auto const type = vmo->type();
    if constexpr (IsSameV<Derived, VmObjectPaged>) {
        if (type == VmObject::Type::Paged) {
            return static_cast<Derived *>(vmo);
        }
    } else if constexpr (IsSameV<Derived, VmObjectPhysical>) {
        if (type == VmObject::Type::Physical) {
            return static_cast<Derived *>(vmo);
        }
    }
    return nullptr;
}

} // namespace ours::mm

#endif // #ifndef OURS_MM_PM_OBJECT_HPP
