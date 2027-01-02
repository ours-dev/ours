/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_VM_COW_PAGES_HPP
#define OURS_MM_VM_COW_PAGES_HPP 1

#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/object_cache.hpp>
#include <ours/mm/page_request.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_page_list.hpp>
#include <ours/mm/vm_page_splice_list.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>

#include <lockdep/lock_class.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/rc.hpp>
#include <ustl/views/span.hpp>

namespace ours::mm {
class TlbShootdownBatch;
class VmObjectPaged;

/// A group of the copy on write page.
class VmCowPages: public ustl::RefCounted<VmCowPages, ustl::sync::ThreadSafePolicy> {
    using Self = VmCowPages;

  public:
    class Cursor;

    /// What kind of node this is, fixed when it is made: a group of flags, not a bool for each, so
    /// a new one need not be threaded through every factory by hand.
    enum class Flags : u8 {
        /// No flag: an ordinary node.
        None = 0,

        /// A node that holds pages for the nodes below it and is never a VMO of
        /// its own. See is_hidden().
        Hidden = 0_bit,

        /// A node with no relatives and no page source that fills a hole with
        /// the whole 2 MiB block it lies in, when the block fits in the node
        /// and holds nothing yet (fill_block_locked()); a hole where none fits,
        /// or when the allocator has no block, gets one page as any node's.
        LargeBlocks = 1_bit,

        /// Permanent residency for this node. Its frames stay on the pinned
        /// queue and cannot leave through cloning or page transfer.
        Pinned = 2_bit,

        /// This node is a PageSource root or a COW descendant hanging under
        /// one. Immutable after creation so lockless readers (such as
        /// VmObjectPaged::copy_page_by_page() and zero()) can distinguish
        /// source-backed trees from pure anonymous trees without taking locks.
        BackedByPageSource = 3_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

    /// A block: the 512 pages that one 2 MiB leaf of a page table maps, 2 MiB
    /// aligned and physically contiguous. What a node that takes blocks fills
    /// a hole with (fill_block_locked()), what find_block_locked() asks about,
    /// and what a mapping maps as one leaf.
    static constexpr usize BLOCK_SIZE = 2_mb;

    static auto create(Gaf alloc_flags, usize size, ustl::Arc<VmCowPages> *out) -> Status;

    /// A node with no relatives of the kind |flags| says; only LargeBlocks is
    /// one a node with no relatives can be.
    static auto create(Gaf alloc_flags, usize size, Flags flags, ustl::Arc<VmCowPages> *out)
        -> Status;

    /// Creates a root node of |size| bytes whose missing pages are requested from |src|.
    ///
    /// Behavior: A lookup of an unsupplied slot raises a request against |src|
    /// (Cursor::create_read_request()), and the node closes |src| when it dies.
    /// Unidirectional COW children (create_clone_locked()) may hang directly
    /// under such a root: read misses on a child walk up and issue PageRequests
    /// against |src| without writing to the root, while writes privatize
    /// anonymous copies in the child.
    ///
    /// Returns:
    ///   - Status::Ok on success with the new node stored in |*out|.
    ///   - Status::OutOfMem if the node cannot be allocated.
    static auto with_source(ustl::Arc<PageSource> src, Gaf alloc_flags, usize size,
                            ustl::Arc<VmCowPages> *out) -> Status;

    /// A node of |size| bytes hanging under |parent|, in the parent's tree. The child's byte 0 is
    /// the parent's byte |parent_offset|, and it sees the parent only in its first |parent_limit|
    /// bytes: past that it reads as zero however large the child is (a segment's `.bss`, the tail
    /// of its file's last page). The limit is clamped to what the child can hold and to what the
    /// parent has past |parent_offset|, so a caller may pass a length it has not checked. All three
    /// must be page aligned.
    ///
    /// |flags| is what kind of node it is; Flags::Hidden makes one that holds pages for its
    /// children and is never a VMO of its own, see is_hidden(). The child keeps |parent| alive and
    /// takes over its lock (lock()), so a walk from the child up through its ancestors runs under
    /// one mutex. It is put on the parent's list of children and takes itself off when it dies.
    /// Only a test makes a node this way; in the tree the rest of the kernel builds, a parent sits
    /// above a node only because a clone put a hidden node there (create_clone_locked()).
    static auto create_child(ustl::Arc<VmCowPages> parent, u64 parent_offset, u64 parent_limit,
                             usize size, Flags flags, ustl::Arc<VmCowPages> *out) -> Status;

    /// A copy-on-write clone of [offset, offset + size) of this node: a new node that sees what
    /// this one sees there, and neither ever sees the other's later writes.
    ///
    /// Nothing is copied. If this node holds pages of its own in the range they move, all of this
    /// node's pages together, into a new hidden node put between this node and its parent, and this
    /// node and the clone hang under it; every page the clone can see is then seen by one more
    /// node, which its share count records. If this node holds nothing in the range and already
    /// hangs under a hidden node, the clone hangs under that one, so a program started many times
    /// makes one hidden node with many leaves, not a chain.
    ///
    /// The clone sees this node's bytes only up to the end of this node: past it reads as zero
    /// however large |size| is. |offset| and |size| must be page aligned, and a hidden node cannot
    /// be cloned: BadState.
    ///
    /// Write is taken from every mapping of the pages that move, through the objects registered
    /// over this node (range_change_locked()), since the pages become shared and a writable mapping
    /// would write to all of their viewers. What this cannot check, because pinning is the object's
    /// and not the pages', is that none of them is pinned: the object that calls this has to check
    /// that, and answer BadState for a pinned node or page. The lock is taken by the caller. |end|
    /// is where the clone stops seeing this node: an object that shows a window of the pages passes
    /// the end of its window, so a clone of a slice does not see the parent's bytes past the slice;
    /// it is clamped to this node's own size, so a caller with no window passes ~0.
    TA_REQUIRES(m_lock)
    auto create_clone_locked(u64 offset, usize size, u64 end, ustl::Arc<VmCowPages> *out) -> Status;

    /// Where a node is between being made and its memory being given back.
    enum class LifeCycle : u8 {
        /// An ordinary node that no view has been attached to: only its
        /// destructor ends it.
        Init,
        /// It has had a view, or it is hidden.
        Alive,
        /// One thread is taking it out of the tree.
        Dying,
        /// Off its parent's list, holding no page and no parent.
        Dead,
    };

    /// A node dies when nothing can reach it any more, which is not when its
    /// last reference goes: an Alive node with no view and no child gives back
    /// what it holds and leaves the tree now, and so may each ancestor it held.
    /// Called when a view has detached, with no lock of this tree held.
    auto maybe_dead_transition() -> void;

    [[nodiscard]]
    TA_REQUIRES(m_lock) auto life_cycle_locked() const -> LifeCycle {
        return m_life_cycle;
    }

    /// The node this one hangs under, or null. A raw pointer for the life of
    /// the lock: it is only valid while the tree does not change.
    [[nodiscard]]
    TA_REQUIRES(m_lock) auto parent_locked() const -> VmCowPages const * {
        return m_parent.as_ptr();
    }

    /// Whether this is a node that only holds pages its children share.
    ///
    /// A hidden node is never written: what it holds is content that at least
    /// two nodes below it can see, and a write would be seen by all of them.
    /// Its pages leave it by being copied or moved out into a node that
    /// writes, never by a write to it, so an owned page is refused here and its
    /// pages are never reported writable.
    ///
    /// Flags::Hidden, fixed when the node is made, so it needs no lock.
    [[nodiscard]]
    FORCE_INLINE
    auto is_hidden() const -> bool {
        return !!(m_flags & Flags::Hidden);
    }

    /// How many pages this node itself holds, not counting any it can see
    /// through a parent. A zero marker is no page.
    [[nodiscard]]
    TA_REQUIRES(m_lock) auto nr_pages_locked() const -> usize {
        return m_pages.num_pages();
    }

    [[nodiscard]]
    FORCE_INLINE
    auto uses_large_blocks() const -> bool {
        return !!(m_flags & Flags::LargeBlocks);
    }

    [[nodiscard]]
    FORCE_INLINE
    auto is_pinned() const -> bool {
        return !!(m_flags & Flags::Pinned);
    }

    /// How many of the pages of [offset, offset + len), in this node's own
    /// bytes, this node holds itself; a page its parent would supply is not
    /// counted, and neither is a zero marker.
    [[nodiscard]]
    TA_REQUIRES(m_lock) auto nr_pages_in_locked(u64 const offset, u64 const len) const -> usize {
        if (len == 0 || offset >= m_size) {
            return 0;
        }
        auto const clamped = std::min<u64>(len, m_size - offset);
        return m_pages.num_pages_in(static_cast<PgOff>(offset >> PAGE_SHIFT),
                                    static_cast<PgOff>(((offset + clamped - 1) >> PAGE_SHIFT) + 1));
    }

    /// Attaches |view| to this node's view group (becoming representative if
    /// none exists yet). Called from VmObjectPaged's constructor under m_lock.
    TA_REQUIRES(m_lock)
    auto attach_view_locked(VmObjectPaged &view) -> void;

    /// Detaches |view| from this node's view group, promoting a sibling if
    /// |view| was the representative. Called from ~VmObjectPaged() under m_lock.
    TA_REQUIRES(m_lock)
    auto detach_view_locked(VmObjectPaged &view) -> void;

    /// Notify the representative VMO of a page-table operation in this node's
    /// byte range. The notification completes under the tree lock before the
    /// caller changes the page slots or releases frames.
    TA_REQUIRES(m_lock)
    auto range_change_locked(usize offset, usize len, RangeOp op) -> void;

    /// Accumulates a page-table operation across every view over this node into
    /// |batch| without flushing yet; the caller must flush |batch| while still
    /// holding |m_lock| before releasing any unmapped frames.
    TA_REQUIRES(m_lock)
    auto range_change_locked(usize offset, usize len, RangeOp op, TlbShootdownBatch &batch) -> void;

    /// Whether any VMO view over this node currently has at least one mapping.
    [[nodiscard]]
    TA_REQUIRES(m_lock) auto has_mappings_locked() const -> bool;

    /// Harvests hardware accessed bits across every user mapping of this
    /// source-backed node's resident pages, coalescing TLB invalidations across
    /// its views and mappings. Returns how many leaves had their bit cleared.
    auto harvest_accessed(AccessedVisitor visit, void *context) -> usize;

    /// harvest_accessed() across every live source-backed VmCowPages.
    static auto harvest_all_reclaimable_accessed(AccessedVisitor visit, void *context) -> usize;

    /// What reclaim_page() or dedup_zero_page() did.
    enum class ReclaimResult : u8 {
        /// The page is gone from the node, unmapped and freed. The next access
        /// to its offset asks the page source for it again, or, for a page
        /// that was all zero, finds a zero marker and reads zero.
        Evicted,
        /// The page is here and stays: it is not one the node can give back.
        Kept,
        /// The page is no longer the node's at that offset; nothing was done.
        Gone,
    };

    /// Gives |page|, the one a reclaimer found at |index| of this node, back
    /// to the system if it can be asked of the page source again: removes it
    /// from every mapping of every object over the node, takes it out of the
    /// node and frees it. Takes the node's lock itself.
    ///
    /// A reclaimer finds a page on a queue, with no lock of this node held, so
    /// everything it was told is checked again here: the page may have moved,
    /// gone, or been written since. Only a page the queues still file as
    /// reclaimable is evicted, and a page written is never that (see
    /// file_dirty_locked()).
    ///
    /// The last reference to this node must not be released by the caller
    /// while it holds a queue lock; the caller holds one of its own.
    auto reclaim_page(PgOff index, VmPage *page) -> ReclaimResult;

    /// Replaces |page|, the one a reclaimer found at |index| of this node among those committed in
    /// place of zero content, by a zero marker if it is all zero: removes it from every mapping and
    /// frees it, so a read then maps the shared zero page and a write commits a new one. Takes the
    /// node's lock itself and checks what the reclaimer was told again, as reclaim_page() does. A
    /// non-zero page stays mapped writable and moves to the anonymous queue; a page that looks zero
    /// is unmapped across every mapping (completing TLB shootdowns before returning), and if any
    /// mapping existed it is checked a second time once no CPU can write it without faulting on
    /// |m_lock|. If a write raced before the unmap completed, the page stays in its slot on the
    /// anonymous queue and re-faults on next touch; otherwise it becomes a zero marker and is
    /// freed. A page found not to be zero is filed anonymous, so it is not the reclaimer's again;
    /// so is one this node cannot dedup: a hidden node's pages are shared with the nodes below it,
    /// whose mappings are not this node's to take Write from.
    auto dedup_zero_page(PgOff index, VmPage *page) -> ReclaimResult;

    /// One candidate slot queued for batched eviction or zero-page dedup.
    struct ReclaimItem {
        PgOff index = 0;
        VmPage *page = nullptr;
    };

    /// Evicts every still-reclaimable page in |items| under a single hold of
    /// this node's lock, coalescing contiguous virtual runs and flushing TLB
    /// invalidations in one batch before unfiling and freeing the frames.
    /// Returns how many frames were evicted.
    auto reclaim_pages(ustl::views::Span<ReclaimItem const> items) -> usize;

    /// Deduplicates every still-zero zero-fork page in |items| into a zero
    /// marker under a single hold of this node's lock, coalescing TLB
    /// invalidations across the batch and moving non-zero pages to the
    /// anonymous queue. Returns how many frames were freed.
    auto dedup_zero_pages(ustl::views::Span<ReclaimItem const> items) -> usize;

    /// How many nodes hang directly under this one.
    [[nodiscard]]
    TA_REQUIRES(m_lock) auto nr_children_locked() const -> usize {
        return m_children.size();
    }

    /// How many pages of this node are pinned.
    TA_REQUIRES(m_lock)
    auto nr_pinned_pages_locked() const -> usize {
        return m_nr_pinned_pages;
    }

    TA_REQUIRES(m_lock)
    auto lookup_cursor_locked(usize offset, usize size) -> Cursor;

    /// One 2 MiB block as this node sees it: where its frames start, and
    /// whether the node may write them.
    struct FoundBlock {
        PhysAddr base;
        bool writable;
    };

    /// Whether the 512 pages this node sees in [offset, offset + 2 MiB) are one
    /// block, so that a mapping may map them with one 2 MiB leaf: all held by
    /// the same node, this one or an ancestor, physically contiguous from a
    /// 2 MiB aligned frame. Writable when that node is this one and not hidden,
    /// as require_read_page() decides for one page. None when any page is
    /// missing, a zero marker, held elsewhere or out of line, and when the
    /// range does not fit in the node or |offset| is not 2 MiB aligned.
    ///
    /// Asked of the pages because nothing else knows: a block's frames are
    /// independent pages from the moment it is allocated (fill_block_locked()),
    /// any of them may since have been copied or taken, and what a clone sees
    /// mixes its own pages with an ancestor's. The first and the last page are
    /// asked first, which settles most windows that are not one block.
    [[nodiscard]]
    TA_REQUIRES(m_lock) auto find_block_locked(u64 offset) -> ustl::Option<FoundBlock>;

    /// The lock of every VmObjectPaged over these pages (VmObjectPaged::lock()): over the page
    /// tree. Each such object's list of mappings has a lock of its own, taken inside this one
    /// (VmObject::mappings_lock()). It lives with the pages because more than one object can sit on one set of pages:
    /// a slice child shares its parent's VmCowPages, and a lock in the object would give parent and
    /// child different mutexes over the same page tree. The mutex is the tree's (HierarchyState),
    /// so one lock covers the walk from a leaf to the pages it reads; a VmCowPages with no
    /// relatives is a tree of one.
    TA_RETURN_CAPABILITY(m_lock) FORCE_INLINE auto lock() const -> lockdep::Lock<sync::Mutex> & {
        return m_lock;
    }

    /// The order every guard of lock() names.
    [[nodiscard]]
    FORCE_INLINE
    auto lock_order() const -> LockOrder {
        return LockOrder{m_lock_order};
    }

    /// Makes |page| this node's page |index|: given the VMM role and inserted
    /// Owned, so that this node frees it when it dies. |page| must be an
    /// allocated frame nobody else owns -- one from the allocator, or one
    /// taken off the reserved books with unwire_frame(). OutOfMem when the
    /// page list cannot grow and AlreadyExists for a slot already full; the
    /// caller still owns |page| then.
    TA_REQUIRES(m_lock)
    auto add_new_page_locked(usize index, VmPage *page) -> Status;

    /// Records that this node's page |index| is zero, with no page behind it:
    /// a zero marker (VmPageOrMarker). A read of it is the shared zero page,
    /// a write gets a zeroed page in its place, it hides whatever the node's
    /// ancestors hold there, and a node with a page source does not ask the
    /// source for it. OutOfMem when the page list cannot grow, AlreadyExists
    /// for a slot that holds a page or a marker already.
    ///
    /// Not for a hidden node, which nothing writes: a marker reaches one only
    /// by moving there with a clone.
    TA_REQUIRES(m_lock)
    auto add_zero_marker_locked(usize index) -> Status;

    /// Stops this node's pages coming from its page source: every request
    /// outstanding is completed, its waiter retries and fails, and a fault on
    /// a page that is not here fails at once instead of asking. The pages
    /// supplied before stay, and keep being read and mapped (decision D5 of
    /// .agents/tasks/archive/2610/user-pager). Nothing for a node with no source.
    TA_REQUIRES(m_lock)
    auto detach_source_locked() -> void;

    /// The owner id of the provider behind this node's page source, none for
    /// a node with no source (PageProvider::owner_id()). The source is set
    /// when the node is made, so this takes no lock.
    [[nodiscard]]
    auto page_source_owner_id() const -> ustl::Option<u64>;

    /// Whether this node was created with a page source (with_source()). Fixed
    /// at creation time, so reading it requires no lock.
    [[nodiscard]]
    FORCE_INLINE
    auto has_page_source() const -> bool {
        return static_cast<bool>(m_page_source);
    }

    /// Reports whether this node has a page source or hangs under a page-source root (lockless).
    [[nodiscard]]
    FORCE_INLINE
    auto has_root_page_source() const -> bool {
        return !!(m_flags & Flags::BackedByPageSource);
    }

    /// Puts the slots of |pages|, in order, one for each page of
    /// [offset, offset + len), into a node with a page source. Into a slot
    /// that is empty: a page goes in as it is, and a zero marker or a gap goes
    /// in as a zero marker. The gap too, because here an empty slot means "ask
    /// the source", and the source has just said what is there: zero. Into a
    /// slot that already holds a page or a marker nothing goes, since the
    /// content there is already what the source supplied, and a page that
    /// would have is freed. The source hears of each run of slots filled,
    /// which completes the requests waiting on them.
    ///
    /// NotSupported for a node with no source, BadState once the source is
    /// detached, and OutOfMem when the page list cannot grow: what was put in
    /// before that stays, and the rest of |pages| is freed with the list.
    TA_REQUIRES(m_lock)
    auto supply_pages_locked(u64 offset, u64 len, VmPageSpliceList *pages) -> Status;

    /// Takes the content of [offset, offset + len) out of this node into
    /// |pages|, a fresh list as long as the range, at the same places, and
    /// leaves the range reading zero: each page and zero marker moves, and an
    /// offset with neither is a gap. First the range is unmapped from every
    /// mapping of every object over the node (range_change_locked()), since a
    /// frame that leaves has to leave no entry behind.
    ///
    /// In a copy-on-write tree, a page this node only sees through an
    /// ancestor is shared content, and is made the node's own first, as a
    /// write would make it (cow_page()): copied, or taken from the hidden node
    /// when this node is its last viewer. And where a page further up would
    /// show through once the node's slot is empty, the slot keeps a zero
    /// marker, so that what was taken reads as zero and not as the ancestor's
    /// old bytes. A zero marker further up needs nothing: it reads as zero.
    ///
    /// The content does not change until every step that can fail is done:
    /// making the shared pages the node's own (OutOfMem, and the node owns
    /// copies of what it saw, which reads the same), and making room in the
    /// list for every slot that moves (OutOfMem, and nothing moved). From
    /// there nothing allocates: a slot that keeps a marker has its page
    /// swapped for one in place.
    ///
    /// NotSupported for a node with a page source: its pages are the source's
    /// content, not the caller's to move.
    /// BadState for a permanently pinned node or a counted pin in the range.
    TA_REQUIRES(m_lock)
    auto take_pages_locked(usize offset, usize len, VmPageSpliceList *pages) -> Status;

    /// Makes every page of [offset, offset + len) read zero. Page aligned and
    /// inside the node. A page of the node's own is given back, and the slot
    /// keeps a zero marker only where a page further up would show through it;
    /// a hole that already reads zero is left alone. A pinned page is zeroed in
    /// its frame, and keeps the entries that map it: they may be wired.
    ///
    /// For a node with no page source. OutOfMem when the page list cannot grow
    /// for a marker: the pages before that one read zero, the rest as before.
    TA_REQUIRES(m_lock)
    auto zero_pages_locked(usize offset, usize len) -> Status;

    /// Makes [offset, offset + len), which lies inside one page, read zero and
    /// leaves the rest of the page as it reads. A page the node only sees
    /// through an ancestor is made its own first; a hole that reads zero stays
    /// a hole. For a node with no page source. OutOfMem, with nothing changed,
    /// when the copy cannot be made.
    TA_REQUIRES(m_lock)
    auto zero_in_page_locked(usize offset, usize len) -> Status;

    /// Gives back the pages of [offset, offset + len): each leaves the node and
    /// goes to the allocator, and the range reads zero, as any hole of a node
    /// with no parent does. Page aligned and inside the node; an object's
    /// window is its caller's to translate.
    ///
    /// Every entry that maps one of them goes first, in every object over the
    /// node (range_change_locked()), so that no mapping reaches a frame that
    /// has left. A zero marker or a zero interval in the range stays: with
    /// nothing above it, it reads zero as an empty slot does.
    ///
    /// NotSupported for a node with a parent, where a hole reads what is above
    /// it and not zero, and for one with a page source, whose pages are the
    /// source's content.
    /// BadState for a permanently pinned node or a counted pin in the range.
    TA_REQUIRES(m_lock)
    auto decommit_locked(usize offset, usize len) -> Status;

    /// Frees the pages in [first, last), which are this node's and shared with
    /// no other: the one place a node's pages go back to the allocator without
    /// leaving through a parent or a splice. Zero markers stay.
    TA_REQUIRES(m_lock)
    auto free_pages_locked(PgOff first, PgOff last) -> void;

    /// Makes the node |new_size| bytes long, a whole number of pages. Growing
    /// sets the size and nothing else: the tail is holes, which read zero.
    /// Shrinking takes every entry that maps the tail (range_change_locked()),
    /// frees its pages, and drops its zero markers and intervals, so that a
    /// later growth shows zero and never what the tail held.
    ///
    /// Only a node with no parent, no child, no page source and no permanent
    /// pin: NotSupported for any other. BadState when a page of the tail holds
    /// a pin. OutOfMem when a zero interval across the new end cannot be cut,
    /// with nothing changed. On any failure the node is as it was.
    ///
    /// The object's own size is its caller's to keep in step.
    TA_REQUIRES(m_lock)
    auto resize_locked(usize new_size) -> Status;

    enum class CommitMode : u8 {
        Owned,
        Pin,
    };

    /// Materializes the node's own pages in order and optionally pins each one.
    /// |nr_done| counts the completed prefix, including on error. On ShouldWait
    /// the caller drops the lock, waits on |request| and resumes after that prefix.
    TA_REQUIRES(m_lock)
    auto commit_range_locked(usize offset, usize size, CommitMode mode, MultiPageRequest &request,
                             usize &nr_done) -> Status;

    /// Undoes one pin of each page of [offset, offset + size). BadState, and no
    /// pin undone, if any page of the range holds none: unpinning what was not
    /// pinned is the caller's bug, and a count that wrapped would hold a page
    /// for ever. A page whose last pin goes is filed again as its kind says,
    /// and a page of a node with a page source as written, not reclaimable:
    /// the pin handed it to a device that may have changed it.
    TA_REQUIRES(m_lock)
    auto unpin_range_locked(usize offset, usize size) -> Status;

  private:
    /// Where a node's lock stands among the locks of its class held together:
    /// they are taken lowest first, and a node's is lower than its parent's, so
    /// a thread only ever goes up a chain. A root is at the top, a hidden node
    /// put under a hidden node DELTA below it, and every other node at
    /// FIRST_ANON, or GAP below its parent when that is lower: under a parent
    /// that is not hidden, with room for hidden nodes to go in between.
    static constexpr u64 LOCK_ORDER_DELTA = 3;
    static constexpr u64 LOCK_ORDER_ROOT = ~u64{0} - 3;
    static constexpr u64 LOCK_ORDER_FIRST_ANON = ~u64{0} / 2;
    static constexpr u64 LOCK_ORDER_GAP = u64{1} << 32;

    /// The order of a node put under |parent|.
    [[nodiscard]]
    static auto order_below(u64 const parent) -> u64 {
        return std::min(LOCK_ORDER_FIRST_ANON, parent - LOCK_ORDER_GAP);
    }

    /// One node held by its lock, or none: what a walk up keeps of the node it
    /// has reached, and what death holds of this node and a sibling.
    class LockedNode {
      public:
        LockedNode() = default;
        explicit LockedNode(VmCowPages *node);
        LockedNode(VmCowPages *node, u64 order);
        LockedNode(LockedNode &&other) noexcept;
        auto operator=(LockedNode &&other) noexcept -> LockedNode &;
        ~LockedNode();

        /// Lets the node's lock go.
        auto reset() -> void;

      private:
        VmCowPages *m_node{nullptr};
        Guard<sync::Mutex>::Adoptable m_held;
    };

    /// Every ancestor of a node, locked from its parent to the root, for what
    /// changes or reads the whole chain at once. The held locks are strung on
    /// the nodes themselves, so a chain of any length needs no memory, and it
    /// is let go as it was taken even if the tree has changed meanwhile.
    class LockedChain {
      public:
        explicit LockedChain(VmCowPages &from);
        ~LockedChain();

      private:
        LockedChain(LockedChain const &) = delete ("it releases the locks it took once");
        auto operator=(LockedChain const &)
            -> LockedChain & = delete ("it releases the locks it took once");

        VmCowPages *m_first{nullptr};
    };

    /// RefCounted::destroy() calls ~T() when the last reference goes; the
    /// destructor stays private otherwise, as MemCache and Dispatcher do.
    friend class ustl::RefCounted<VmCowPages, ustl::sync::ThreadSafePolicy>;

    /// ObjectCache<VmCowPages> placement-news and destroys T, so it needs the
    /// constructor that stays private to everyone else.
    friend class ObjectCache<VmCowPages>;

    /// |parent| is empty for a node that hangs under nothing;
    /// create_child() clamps |parent_limit| before it gets here.
    VmCowPages(Gaf alloc_flags, usize size, ustl::Arc<VmCowPages> parent, u64 parent_offset,
               u64 parent_limit, Flags flags, u64 lock_order);

    ~VmCowPages();

    /// Whether alloc_pages() must zero-fill the allocated frame before
    /// returning it. Skip is reserved for callers that immediately overwrite
    /// every byte of the frame before exposing it (such as a copy-on-write
    /// fork).
    enum class ZeroFill : u8 {
        Zero,
        Skip,
    };

    /// A frame of |order| for this node, with its flags and requested zeroing
    /// discipline. A node that can wait (Gaf::CanWait) may be told to while
    /// free memory is short: then |request| is raised and this answers
    /// ShouldWait, and the call retried after the wait takes the frame the
    /// request got. Without a |request|, from a caller that holds locks it
    /// cannot let go of, the same answer is OutOfMem, as for a waiter that was
    /// refused.
    auto alloc_pages(usize order, VmPage **page, AnonymousPageRequest *request, ZeroFill zero_fill)
        -> Status;

    /// Which queue a newly inserted page belongs on in file_page_locked():
    /// owned anonymous content, a freshly zeroed page eligible for zero-page
    /// deduplication, clean content supplied by an attached page source, or
    /// dirty/unpinned content owned by a page-source node. Reclaimable is
    /// opt-in so a write path cannot accidentally file dirty data onto the
    /// eviction ring.
    enum class Fill : u8 {
        /// Owned content that cannot be evicted back to a page source.
        Anonymous,

        /// Freshly zeroed page eligible for zero-page deduplication.
        ZeroFork,

        /// Clean content supplied by an attached page source (evictable).
        Reclaimable,

        /// Dirty or unpinned content of a page-source node (non-evictable,
        /// preserving source-backed dirty identity for future writeback).
        PagerDirty,
    };

    /// Inserts |page| at |index| as an owned VMM page and files it with |fill|.
    TA_REQUIRES(m_lock)
    auto insert_new_page_locked(usize index, VmPage *page, Fill fill) -> Status;

    /// Files |page|, just put at |index| of this node, on its node's page
    /// queue for its kind, with the backlink to this node: pinned for a
    /// pinned node, reclaimable only when |fill| is Reclaimable (with an
    /// attached page source), zero-fork when |fill| is ZeroFork, and
    /// anonymous otherwise. Called with this node's lock held, right after
    /// the page went into the page list, so that a page is never in the list
    /// and on no queue while anyone else can look.
    TA_REQUIRES(m_lock)
    auto file_page_locked(VmPage *page, PgOff index, Fill fill) -> void;

    /// The pages in this node's list now belong to it: after it took another
    /// node's list whole (a clone's pages, to the new hidden node).
    auto own_all_pages_locked() -> void;

    /// |page| now belongs to |owner|, at |index|, on the queue it is on.
    static auto set_page_owner(VmPage *page, VmCowPages *owner, PgOff index) -> void;

    /// zero_pages_locked() for the one page |index|. |unmap| says that the
    /// entries over it have not been removed yet.
    TA_REQUIRES(m_lock)
    auto zero_slot_locked(PgOff index, bool unmap) -> Status;

    /// Takes |page| off its queue and drops its backlink: it leaves the node
    /// for a list of pages taken. Before free_page() or a hand-over, since a
    /// frame has one list hook, and the free lists use it too.
    static auto unfile_page(VmPage *page) -> void;

    /// |page|, which a write is about to change in place at |index|, is no
    /// longer clean content the page source can supply again: if this node has
    /// one, the page leaves the reclaimable queues for the pager-dirty queue,
    /// staying non-evictable while preserving its source-backed identity for
    /// future writeback. A pinned node's page is already where it belongs.
    TA_REQUIRES(m_lock)
    auto file_dirty_locked(VmPage *page, PgOff index) -> void;

    /// Takes |page| off its queue and gives it back to the allocator.
    static auto free_page(VmPage *page) -> void;

    /// Whether a page of [first, last) holds a counted pin: a device has its
    /// frame's address, so the page cannot leave the node.
    [[nodiscard]]
    TA_REQUIRES(m_lock) auto has_pinned_page_locked(PgOff first, PgOff last) const -> bool;

    /// Fills the hole at |offset| with the whole 2 MiB block it lies in, and answers the block's
    /// page at |offset|; null, with nothing changed, when the node does not take blocks
    /// (Flags::LargeBlocks, no parent, no page source), the block's range does not fit in the node
    /// or holds a page or a zero marker already, or the allocator has no block or the page list
    /// cannot grow. The caller then fills the hole with one page. The block is an order-9
    /// allocation made into 512 frames of order 0 as it arrives, each a page of this node on its
    /// own, and nothing records that they were one block: a record would have to be cleared by
    /// every path that takes one away, and a head left saying order 9 would make any free by the
    /// frames' own order free the whole block from under the other pages. Whether a range is still
    /// one block is asked of the pages by their addresses when it matters.
    [[nodiscard]]
    TA_REQUIRES(m_lock) auto fill_block_locked(u64 offset) -> VmPage *;

    /// What a node sees at an offset, with where it was found: a page, a zero
    /// marker, a page-source miss, or nothing. Nothing is what the walk
    /// answers when it reached an anonymous root, or a node's limit, without
    /// meeting content; it reads as zero. A page-source miss means the walk
    /// reached a PageSource root (this node or an ancestor) with an empty slot
    /// inside the visible window, and the caller must raise a PageRequest
    /// against |owner|'s page source at |offset|.
    struct FoundContent {
        /// The page, or null for a zero marker, source miss, and nothing.
        VmPage *page;
        /// Whether what was found is a zero marker: zero, and recorded so.
        bool zero_marker;
        /// True when the walk reached a PageSource node with an empty slot in
        /// the caller's visible window.
        bool source_miss;
        /// The node that holds the page, marker, or page source, this one or
        /// an ancestor, and its offset in that node's coordinates. Null and 0
        /// for nothing.
        VmCowPages *owner;
        u64 offset;
        /// Remaining bytes visible to the caller from |offset| in |owner| when
        /// |source_miss| is true (0 otherwise).
        u64 source_limit;
        /// The owner's lock, when the owner is an ancestor; held for as long
        /// as this is, so no other walk may be made meanwhile.
        LockedNode held;
    };

    /// The ancestors a run of lookups has climbed to, from a node's parent up,
    /// each locked the first time it is reached and held until the run ends, so
    /// a lookup that goes no higher than an earlier one takes no lock. Strung on
    /// the nodes as LockedChain's are.
    class LockedPath {
      public:
        /// |from| is held by the caller for as long as this is.
        explicit LockedPath(VmCowPages &from) : m_from(&from) {}
        ~LockedPath();

        /// find_content() of the node the path starts at. The locks stay with
        /// the path and not with the answer.
        [[nodiscard]]
        auto find(u64 offset) -> FoundContent;

      private:
        LockedPath(LockedPath const &) = delete ("it releases the locks it took once");
        auto operator=(LockedPath const &)
            -> LockedPath & = delete ("it releases the locks it took once");

        VmCowPages *m_from;
        VmCowPages *m_first{nullptr};
    };

    /// What this node sees at |offset|, an offset in its own coordinates: the
    /// content of its own slot if that holds any, and if not the nearest
    /// ancestor's. One walk for both, because they are one question -- what
    /// does this node see here -- and its answer is where the content was
    /// found: a page in the node's own store may be written, and a page found
    /// further up is shared content that a writer has to copy or take first.
    /// A zero marker stops the walk as a page does, which is how it hides the
    /// pages above it.
    ///
    /// The lock is held by every caller. It is not annotated, for the reason
    /// m_pages is not guarded: the callers include Cursor, which the analysis
    /// cannot tie to the lock.
    ///
    /// It loops while the offset is below the node's parent limit, looking in
    /// the node and then adding the parent offset to go up.
    [[nodiscard]]
    auto find_content(u64 offset) -> FoundContent;

    /// find_content() from the parent up, leaving this node's own slot out:
    /// each ancestor is locked before the one below it is let go, so no merge
    /// carries content past the walk.
    [[nodiscard]]
    auto find_above(u64 offset) -> FoundContent;

    /// Gives this node a page of its own at |offset|, out of |found|, the page an ancestor shows
    /// there now, and answers it. The node may write the page it gets.
    ///
    /// A page held by a hidden node is shared with every node that sees it, and its share count
    /// says how many others do. Above zero someone else still sees it, so this node gets a copy (a
    /// fork) and the count drops by one. At zero this node is the only one left and takes the page
    /// itself (a migrate): the hidden node lets go of it and nothing is copied. A page held by a
    /// node that is not hidden belongs to a node that can still write it, so it is only ever copied
    /// and no count is touched.
    ///
    /// Everything that can fail is done before anything changes: the copy is allocated and put into
    /// this node's store first, and only then is the share count dropped or the page taken from the
    /// hidden node, neither of which can fail, so a failure leaves the tree as it was. All of it
    /// runs under the one lock the caller holds, from the count that decides to the count that
    /// changes: two writers that each read "one other viewer" and then both fork would leave the
    /// count below zero, and a writer that reads zero while another still reads the page would take
    /// a page the other keeps seeing.
    ///
    /// CowUnmap says whether cow_page() must unmap existing read-only mappings of the inherited
    /// frame when forking a copy. Callers that already unmapped the enclosing range under the same
    /// held lock (take_pages_locked()) pass AlreadyUnmapped to avoid repeating per-page mapping
    /// walks.
    enum class CowUnmap : u8 {
        Required,
        AlreadyUnmapped,
    };

    [[nodiscard]]
    auto cow_page(u64 offset, FoundContent found, AnonymousPageRequest *request, CowUnmap unmap)
        -> ktl::Result<VmPage *>;

    /// Whether a page further up the tree shows at |offset| of this node when
    /// its own slot is empty: a page an ancestor holds, within this node's
    /// limit. A zero marker further up is no page. What take_pages_locked()
    /// asks of each slot it empties, to know whether the slot has to keep a
    /// zero marker to hide it.
    TA_REQUIRES(m_lock)
    auto shows_ancestor_page_locked(u64 offset) -> bool;

    /// Whether |leaf_offset| (in this node's coordinates) is shadowed by a page,
    /// zero marker, or zero interval in this node or any intermediate node
    /// strictly below |ancestor|. Called under the tree's lock (not annotated
    /// because callers invoke it from range-walk lambdas and across sibling
    /// nodes sharing the same HierarchyState mutex).
    [[nodiscard]]
    auto is_shadowed_below_locked(u64 leaf_offset, VmCowPages const *ancestor) const -> bool;

    /// A leaf that dies is one viewer fewer of every page it sees through its
    /// ancestors: a page it was the only viewer of has none left and is freed,
    /// and the share count of any other drops by one. Pages of its own are
    /// die()'s to free, and a page it forked or took is no longer one it sees.
    /// Nothing for a node that is not a viewer, a hidden one.
    TA_REQUIRES(m_lock)
    auto release_viewed_pages_locked() -> void;

    /// This node stops viewing |found|, a page of a hidden ancestor it saw
    /// through an empty slot: the page's share count drops by one, or, when
    /// this node was its last viewer, the page leaves the hidden node and is
    /// freed. What a leaf's death does to each page it sees, and what a zero
    /// marker put over such a page does to that one.
    TA_REQUIRES(m_lock)
    auto stop_viewing_locked(FoundContent const &found) -> void;

    /// A hidden node left with one child is a pointless step for everything
    /// below it to climb, so it is merged into that child. Its pages the child
    /// can see move into the child, the rest are freed because nobody sees them,
    /// and the child takes over its parent link, with its offset and limit
    /// composed with the child's own. The hidden node is then off every list,
    /// holds nothing, has no parent, and is freed once the caller releases the
    /// tree lock and drops the last reference to it.
    ///
    /// Moving a page can fail, for the tree that holds it may have to grow, and
    /// then the merge stops where it is: the pages moved are the child's, the
    /// rest are still visible through the hidden node, and the hidden node stays
    /// a step between them until its child dies. Nothing is lost or seen twice.
    ///
    /// The caller holds a reference to this node, and still does when this
    /// returns: the child's own is dropped here and must not be the last.
    /// Nothing here takes a reference to the child.
    TA_REQUIRES(m_lock)
    auto merge_into_only_child_locked() -> void;

    /// Dies if this node is Alive with no view and no child, and returns the
    /// reference it held on its parent; empty otherwise, and for a root.
    auto die_if_unreachable() -> ustl::Arc<VmCowPages>;

    /// The transition itself, for the one thread that made the node Dying.
    auto die() -> ustl::Arc<VmCowPages>;

    /// Makes a node and adopts it. The one place a VmCowPages is allocated, so
    /// create(), create_child() and the clone do not each spell out the cache
    /// call and its OutOfMem. The node is not linked onto any list: that is
    /// the caller's, under the lock.
    static auto make_node(Gaf alloc_flags, usize size, ustl::Arc<VmCowPages> parent,
                          u64 parent_offset, u64 parent_limit, Flags flags, u64 lock_order,
                          ustl::Arc<VmCowPages> *out) -> Status;

    /// When no page sources exists, it will be used in frame allocation request.
    Gaf m_alloc_flags;
    /// Page list that operates within the virtual memory range of the VMO, from [0, N).
    VmPageList m_pages;
    ustl::Arc<PageSource> m_page_source;
    /// Written under m_lock by resize_locked() and nowhere else, and only on a
    /// node that no other node hangs under or from.
    usize m_size;

    /// The node this one hangs under, or empty. A strong reference, so a parent lives as long as
    /// any node below it, whichever handle to it the user closes first; a node that dies hands it
    /// to its caller. The parent's list of children points back with a bare link and owns nothing,
    /// so the two are not a cycle. Every post-construction read and write is under m_lock (die()
    /// included), because merge_into_only_child_locked() rewrites a surviving child's m_parent
    /// under m_lock while that child may be dying.
    ustl::Arc<VmCowPages> m_parent;
    /// Where this node's byte 0 is in the parent, and how many of its bytes
    /// from there on the parent's content covers: this node sees the parent
    /// only in [0, m_parent_limit). Past that it reads as zero.
    ///
    /// Set when the node is made and rewritten only when a clone puts a new
    /// node above this one, under the lock. The readers are cursors, which
    /// are made under it too.
    u64 m_parent_offset;
    u64 m_parent_limit;
    Flags const m_flags;

    /// Mutable runtime facts about this node guarded by m_lock, kept separate
    /// from the immutable creation-time Flags word above so lockless readers of
    /// m_flags never race a read-modify-write under m_lock.
    enum class StateFlags : u8 {
        None = 0,

        /// At least one read lookup on an empty slot handed out the shared
        /// zero page, so a user mapping over this node may cache a read-only
        /// ZERO_PAGE PTE even when m_parent is null.
        MappedZeroPage = 0_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(StateFlags);

    // Not TA_GUARDED over m_pages: the pages are walked by Cursor, which the analysis cannot tie
    // back to this lock. The entry points that make a cursor or commit require it instead.
    mutable lockdep::Lock<sync::Mutex> m_lock{
        lockdep::lock_class<struct VmCowPagesLock, lockdep::ValidationOptions::Nestable>};
    u64 const m_lock_order;

    /// This node's place in a LockedChain, written only by the thread that
    /// holds m_lock that way.
    Guard<sync::Mutex>::Adoptable m_chain_held;
    VmCowPages *m_chain_next{nullptr};

    StateFlags m_state_flags TA_GUARDED(m_lock) = StateFlags::None;

    LifeCycle m_life_cycle TA_GUARDED(m_lock);

    /// How this node is strung on its parent's list of children. A safe link:
    /// the hook's destructor traps if the node is still linked, so a node that
    /// forgot to leave its parent's list cannot be freed quietly.
    ustl::collections::intrusive::ListMemberHook<> m_sibling_hook;
    USTL_DECLARE_HOOK_OPTION(Self, m_sibling_hook, SiblingOptions);
    USTL_DECLARE_LIST(Self, ChildList, SiblingOptions);

    /// The nodes that hang directly under this one, in no particular order. Not references: each
    /// child already holds this node, and a list that held the children would hold them for as long
    /// as this node lives. A child takes itself off when it dies, under the lock. Two rules about
    /// walking it follow from leaving the list taking the tree's lock:
    ///
    ///  - A node on the list may already have lost its last reference: one that never had a
    ///    view dies in its destructor and stays here until that gets the lock. Its fields can
    ///    be read and changed, but a reference cannot be taken with Arc::adopt():
    ///    RefCounted::retain() stops the program on an object being destroyed, in every
    ///    build. A walker that has to hold a node asks Arc::try_adopt(), which answers empty
    ///    for one that is dying.
    ///  - The last reference to a node must not be released while the lock is held:
    ///    ~VmCowPages() stops the program, with a message, in every build, where the thread
    ///    would otherwise wait for itself. Hand the reference to the caller to drop after the
    ///    lock.
    ///
    /// Under the tree's lock, like everything else here that more than one node can see.
    ChildList m_children TA_GUARDED(m_lock);

    /// Non-owning representative of the VMO views over this node, or null
    /// when there are no views. VmObjectPaged maintains it under the tree lock.
    VmObjectPaged *m_representative TA_GUARDED(m_lock) = nullptr;

    /// How many of this node's pages hold a pin (a pin count above zero), kept
    /// beside the pages so that the operations a pin forbids, a clone above all,
    /// can ask in one read. Under the tree's lock, as the pins it counts are.
    usize m_nr_pinned_pages TA_GUARDED(m_lock) = 0;

    /// Links every live source-backed VmCowPages for reverse-mapping page-aging
    /// harvests. Linked once in with_source() and unlinked in ~VmCowPages()
    /// under SOURCE_COW_LIST_LOCK.
    ustl::collections::intrusive::ListMemberHook<> m_source_list_hook;
    USTL_DECLARE_HOOK_OPTION(Self, m_source_list_hook, SourceListOptions);
    USTL_DECLARE_LIST(Self, SourceList, SourceListOptions);

    static SourceList SOURCE_COW_LIST;
    static lockdep::Lock<sync::SpinLock> SOURCE_COW_LIST_LOCK;
};

/// A walk over one contiguous byte range of a VmCowPages, handing out the page for each offset in
/// turn. The cursor holds the position because its callers do not: map_paged() and
/// commit_range_locked() loop `require_*_page(1, ...)` once per page and never say which page they
/// mean. It carries m_offset and m_end, and steps the first in require_owned_page() and
/// require_read_page().
class VmCowPages::Cursor {
    using Self = VmCowPages::Cursor;

  public:
    /// What a lookup hands back: the page, and whether the caller may write it.
    ///
    /// The two are separate because the second is not a property of the page.
    /// The same physical page can be the writer's own in one object and content
    /// on loan from an ancestor in another, and only the cursor, which knows
    /// which object it found the page in, can say which. A caller that maps the
    /// page must map it read-only when |writable| is false, even into a mapping
    /// whose own permission includes Write: the write then faults, asks for an
    /// owned page, and gets the copy instead of the ancestor's page.
    struct PageLookup {
        VmPage *page;
        bool writable;
    };

    ~Cursor() = default;

    /// Hands back the page for the offset the cursor sits on, then steps past it. |will_write|
    /// picks the discipline: a writer needs a page this object owns, a reader would be content with
    /// shared content.
    ///
    /// A request to write always comes back |writable|: a node that sees the page only through an
    /// ancestor is given a page of its own first, by a copy or by taking the page (see cow_page()).
    /// A request to read may not: a node with an ancestor answers with the ancestor's page, on
    /// loan, or the shared zero page, and every caller has to look, because it decides how the page
    /// is mapped.
    ///
    /// |nr_pages| is how far ahead the caller would accept pages for, and is only consulted when a
    /// page source has to be asked; |request| is the caller's stack-allocated waiting token,
    /// threaded down because the fault path must not enter the allocator and risk recursing into
    /// reclaim and faulting again.
    auto require_page(bool will_write, usize nr_pages, MultiPageRequest *request)
        -> ktl::Result<PageLookup>;
    auto require_owned_page(usize nr_pages, MultiPageRequest *request) -> ktl::Result<PageLookup>;

    /// The page a read would find at the cursor, if one is there, then step
    /// past it: the node's own, writable, or one it sees through an ancestor,
    /// read-only. Nothing when there is no page -- a hole, a zero marker, a page
    /// a source has not supplied -- and nothing is allocated or asked for to
    /// make one. What a mapping that maps only what is there wants.
    auto maybe_page() -> ustl::Option<PageLookup>;

    /// A contiguous run of already-resident pages sharing one writability
    /// permission, returned by maybe_pages().
    struct PageRun {
        usize count = 0;
        bool writable = false;
    };

    /// Collects up to |max_pages| consecutive already-resident pages starting
    /// at the cursor that share the same writability, writing their physical
    /// addresses into |out_pa| and advancing the cursor past the returned run.
    /// Never allocates or asks a page source; returns `{0, false}` without
    /// advancing when the current slot has no resident page.
    [[nodiscard]]
    auto maybe_pages(PhysAddr *out_pa, usize max_pages) -> PageRun;

    /// Collects up to |max_pages| consecutive already-resident pages starting
    /// at the cursor whose writability equals |expected_writable|, writing
    /// their physical addresses into |out_pa| and advancing the cursor past
    /// them. Stops at the first hole, zero entry, cursor end, or writability
    /// mismatch; never allocates or asks a page source.
    [[nodiscard]]
    auto maybe_pages_matching(PhysAddr *out_pa, usize max_pages, bool expected_writable) -> usize;

    /// Advances the cursor past an absent slot (at least one page, up to
    /// |max_bytes| and the cursor end). For a standalone node with no parent,
    /// skips directly to the next resident page in the page list.
    [[nodiscard]]
    auto skip_absent(usize max_bytes) -> usize;

    /// After maybe_page() returned NONE (having already stepped to the next
    /// page boundary), advances past any immediately following absent whole
    /// pages up to |max_bytes| and the cursor end, returning the additional
    /// byte count skipped (0 when the current slot holds a resident page or
    /// when the node has a parent).
    [[nodiscard]]
    auto skip_additional_absent(usize max_bytes) -> usize;

    /// Hands pages out without marking them used. Every page the lookups above hand out is marked
    /// used, which brings a page a page source supplied back to its node's newest generation: the
    /// record of an access through the physmap, which no page table entry the aging thread looks at
    /// sees. A caller whose access goes through a page table entry turns that off, because the
    /// entry records the access itself: a hardware fault, and a mapping filled ahead of use. On by
    /// default, because a forgotten mark gets a page in use reclaimed, while one made twice costs
    /// nothing.
    auto disable_mark_accessed() -> void {
        m_flags &= ~Flags::MarkAccessed;
    }

  private:
    friend class VmCowPages;

    Cursor(VmCowPages *owner, usize offset, usize size);
    auto require_read_page(usize nr_pages, MultiPageRequest *request) -> ktl::Result<PageLookup>;
    auto create_read_request(VmCowPages &source_node, u64 source_offset, u64 source_limit,
                             usize nr_pages, PageRequest *request) -> Status;

    /// Marks |result|'s page used, unless disable_mark_accessed() said not to,
    /// and hands |result| back. Every exit that hands a page out goes through
    /// here, so a lookup added later marks too.
    auto handed_out(PageLookup result) -> PageLookup;

    /// Whether a page found in the node's own store may be mapped writable.
    [[nodiscard]]
    auto writable_here(FoundContent const &found) const -> bool;

    /// The page index the cursor currently sits on.
    [[nodiscard]]
    FORCE_INLINE
    auto index() const -> PgOff {
        return PgOff(m_offset >> PAGE_SHIFT);
    }

    /// Step past the page just handed out. Separate from the lookups so all
    /// three exits -- hit, fresh allocation, borrowed page -- advance in one
    /// place and cannot disagree.
    FORCE_INLINE
    auto advance() -> void {
        m_offset += PAGE_SIZE;
    }

  public:
    /// Steps past |size| bytes without handing out their pages: what a caller
    /// that mapped them some other way -- a whole block as one leaf -- does to
    /// go on from the next page.
    FORCE_INLINE
    auto skip(usize const size) -> void {
        DEBUG_ASSERT(size <= m_end - m_offset, "the cursor skipped past the range it was made for");
        m_offset += size;
    }

  private:
    VmCowPages *m_target;
    /// Byte offsets into the owning VMO, not addresses in any address space:
    /// |m_offset| is the slot being served and |m_end| is one past the last
    /// byte this cursor was made for. Byte rather than page offsets to match
    /// the rest of the VmObject interface, which is byte-addressed because a
    /// physical VMO need not begin on a page boundary.
    usize m_offset;
    usize m_end;
    /// A cursor starts with software aging enabled. The caller may only
    /// clear MarkAccessed through disable_mark_accessed() when the access
    /// will be recorded by the page table or when looking without using.
    enum class Flags : u8 {
        MarkAccessed = 0_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);
    Flags m_flags = Flags::MarkAccessed;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_VM_COW_PAGES_HPP
