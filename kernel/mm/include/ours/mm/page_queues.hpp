/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_PAGE_QUEUES_HPP
#define OURS_MM_PAGE_QUEUES_HPP 1

#include <ours/chrono.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/types.hpp>
#include <ours/sync/spin_lock.hpp>

#include <array>
#include <atomic>
#include <utility>

namespace ours::mm {
/// The set of lists a VMM page can sit on while it is owned by a VMO.
///
/// Membership is exclusive: a page is on exactly one of these, or on none.
/// That is not a policy choice but a consequence of the frame descriptor
/// carrying a single list hook (see page::VmmBody in pm_frame.hpp) -- the same
/// hook the buddy allocator threads free frames through. Every entry point
/// here therefore *moves* a page rather than inserting it, and the queue a
/// page currently sits on is recorded in the descriptor so the move can find
/// the list it has to leave.
class PageQueues final {
    using Self = PageQueues;

  public:
    PageQueues() = default;
    ~PageQueues() = default;

    PageQueues(Self const &) = delete;
    auto operator=(Self const &) -> Self & = delete;
    PageQueues(Self &&) = delete;
    auto operator=(Self &&) -> Self & = delete;
    /// How many generations the reclaimable ring holds. Aging advances the
    /// most-recently-used generation into the next slot, so this is also the
    /// number of distinct ages a page can be told apart by before the oldest
    /// generation has to be folded forward.
    static constexpr auto NUM_RECLAIMABLE = 8_usize;

    /// Which kind of queue a page is on, as callers outside see it: the
    /// generations of the reclaimable ring are one kind.
    enum class PageKind : u8 {
        None,
        Pinned,
        Anonymous,
        AnonymousZeroFork,
        Reclaimable,
    };

    /// Files |page|, the one at |pgoff| of |object|, on the queue for its
    /// kind, with that backlink. A page already on a queue moves.
    ///
    /// Pinned: never reclaimed. Anonymous: content of the VMO's own, a copy
    /// or what was supplied. Anonymous zero-fork: committed in place of zero
    /// content, by a write to a hole or a zero marker, so the one kind of
    /// anonymous page likely to be all zero again. Reclaimable: content a
    /// page source supplied, which it can supply again; filed in the newest
    /// generation.
    auto set_pinned(VmPage *, VmCowPages *, PgOff) -> void;
    auto set_anonymous(VmPage *, VmCowPages *, PgOff) -> void;
    auto set_anonymous_zero_fork(VmPage *, VmCowPages *, PgOff) -> void;
    auto set_reclaimable(VmPage *, VmCowPages *, PgOff) -> void;

    /// |page| now belongs to |object|, at |pgoff|, on the queue it is on: for
    /// a page that moves from one node to another (a clone's pages to the new
    /// hidden node, a hidden node's page to the leaf that takes it). Nothing if
    /// the page is on no queue.
    auto set_owner(VmPage *page, VmCowPages *object, PgOff pgoff) -> void;

    /// The kind of queue |page| is on. Under the lock, though the caller holds
    /// the lock of the object that files the page: the aging thread rewrites
    /// the queue byte of a page whose generation it folds, under this lock
    /// alone.
    [[nodiscard]]
    auto kind_of(VmPage const &page) const -> PageKind;

    /// How many pages are on the queues of |kind|.
    [[nodiscard]]
    auto count(PageKind kind) const -> usize;

    /// Takes |page| off whatever queue holds it and drops its backlink.
    ///
    /// This is the other half of the three setters above, and it is not
    /// optional: the setters record a raw `VmCowPages *` in the descriptor,
    /// so a page handed back to the buddy allocator while still queued would
    /// leave both a stale owner pointer and a list node pointing into a frame
    /// that has since been reused for something else.
    auto remove(VmPage *page) -> void;

    /// Re-files |page| into the youngest generation, if it is reclaimable and
    /// not already there. This is the only input the generational scheme has:
    /// without it the generations record when a page was first filed, not when
    /// it was last touched, and aging degenerates into a FIFO.
    auto mark_accessed(VmPage *page) -> void;

    /// Starts the thread that ages this node's reclaimable pages by one
    /// generation every |period|. Once, at boot. BadState if already started,
    /// OutOfMem when there is no thread for it.
    auto start_aging(Duration period) -> Status;

    /// Harvests and then ages the reclaimable pages by one generation now, as
    /// the thread does every period, and puts the thread's next rotation a
    /// period from now. For tests, which want an age without waiting for it.
    auto rotate() -> void;

    /// Gives back up to |target_frames| frames of this node's reclaimable
    /// pages, the oldest first: each is evicted by the node that holds it
    /// (VmCowPages::reclaim_page()). How many frames it gave back, which is
    /// fewer when the queues run out, or hold pages that stay.
    ///
    /// A page is found with no lock of its owner's held, so what the queues
    /// can tell about the owner is a raw pointer. It is made a reference under
    /// the queue lock with Rc::try_adopt(), which gives none for an owner that
    /// has lost its last reference: that owner's destructor takes the pages
    /// off the queues, under this lock, before its storage goes, so while the
    /// lock is held the storage is there. The reference is dropped after the
    /// owner's lock and this one are, and may be the last.
    ///
    /// Takes locks that sleep: not for interrupt context or under a spin lock.
    auto reclaim(usize target_frames) -> usize;

    /// Turns up to |target_frames| of this node's anonymous pages that are all
    /// zero into zero markers, oldest first, and frees them: only pages
    /// committed in place of zero content are looked at (the zero-fork queue),
    /// the ones likely to be zero again. How many frames it freed. A page that
    /// is not zero is moved to the anonymous queue, so it is looked at once.
    /// The lifetime rule and the locks are reclaim()'s.
    auto dedup_zero_pages(usize target_frames) -> usize;

    /// How many generations |page| is behind the newest: 0 for a page filed or
    /// used since the last rotation. Only for a reclaimable page.
    [[nodiscard]]
    auto age_of(VmPage const &page) const -> usize;

    /// How many times the ring has rotated, by the thread or by rotate().
    [[nodiscard]]
    auto rotations() const -> u32 {
        return m_mrugen.load(std::memory_order_relaxed);
    }

  private:
    /// Narrow on purpose: the value is mirrored into a byte of the frame
    /// descriptor's VMM payload, whose budget is counted in pm_frame.hpp.
    enum class QueueType : u8 {
        None,
        Anonymous,
        AnonymousZeroFork,
        Pinned,
        ReclaimableStart,
        ReclaimableEnd = ReclaimableStart + NUM_RECLAIMABLE - 1,
        NumTypes,
    };

    /// A reclaimable page and the reference to its owner that was taken with
    /// it; defined where VmCowPages is complete.
    struct Candidate;

    /// The aging thread's loop: sleeps until the next rotation deadline,
    /// harvests accessed bits, and advances the ring by one generation.
    auto run_aging() -> void;

    /// The oldest reclaimable page whose owner can be held, into |out|, or
    /// false when there is none. A page whose owner is dying is passed over:
    /// it leaves the queue when the destructor gets the lock.
    auto oldest_reclaimable(Candidate *out) -> bool;

    /// The oldest page on the zero-fork queue whose owner can be held.
    auto oldest_zero_fork(Candidate *out) -> bool;

    /// The first page of |list| whose owner can be held, into |out|.
    TA_REQUIRES(m_lock)
    auto adopt_first_locked(VmPage::List &list, Candidate *out) -> bool;

    TA_REQUIRES(m_lock)
    auto set_queue_backlink_locked(VmPage *, VmCowPages *, PgOff, QueueType) -> void;

    /// Detaches |page| from its queue and marks it unqueued. Leaves the
    /// backlink alone: the setters call this to vacate the hook before
    /// re-inserting, and they are about to overwrite the backlink anyway.
    TA_REQUIRES(m_lock)
    auto dequeue_locked(VmPage *page) -> void;

    enum class AgeReason : u8 {
        Timeout,
        Manual,
    };
    friend auto to_string(AgeReason) -> char const *;

    /// Moves every page of this node that a user mapping used since the last
    /// harvest to the newest generation, by the accessed bits of the user
    /// page tables (VmAspace::harvest_all_user_accessed()), and clears those
    /// bits. Another node's pages are left with their bits for that node's own
    /// thread, which walks the same tables. How many bits it cleared.
    auto harvest_accessed() -> usize;

    /// What harvest_accessed() answers for one leaf: true, after marking its
    /// pages used, when they are this node's.
    auto take_accessed(PhysAddr pa, usize size) -> bool;

    /// Ages every reclaimable page by one generation.
    ///
    /// Nothing moves. A page's age is its distance from the most-recently-used
    /// generation, so advancing that generation ages every page already filed,
    /// in constant time and without touching a single descriptor. That is the
    /// whole point of a generational LRU.
    auto rotate_reclaimable_queues(AgeReason reason) -> void;

    /// Empties the oldest generation into the next one and retires its slot.
    ///
    /// Called only when the ring is full, because it is the one operation here
    /// that is not O(1): every page it hands over has to be re-tagged.
    TA_REQUIRES(m_lock)
    auto advance_lru_locked() -> void;

    /// When the thread rotates next: a period after the last rotation, the
    /// thread's or rotate()'s.
    auto next_rotation_due() const -> TimePoint<>;

    static constexpr auto queue_index(QueueType type) -> usize {
        return std::to_underlying(type);
    }

    /// The ring slot holding generation |gen|.
    ///
    /// The generation counters are free-running u32s while the ring has only
    /// NUM_RECLAIMABLE slots, so the mapping has to be modular.
    static constexpr auto reclaimable_queue(u32 gen) -> QueueType {
        return QueueType(std::to_underlying(QueueType::ReclaimableStart) + gen % NUM_RECLAIMABLE);
    }

    /// The generation new and freshly-accessed pages are filed into.
    TA_REQUIRES(m_lock)
    auto mru_queue_locked() const -> QueueType {
        return reclaimable_queue(m_mrugen.load(std::memory_order_relaxed));
    }

    /// Spelled out rather than routed through queue_index(): an inline member
    /// function's body is only compiled at the closing brace of the class, so
    /// it cannot be constant-evaluated by a static data member initializer
    /// that appears in the same class.
    static constexpr auto NUM_QUEUES = std::to_underlying(QueueType::NumTypes);

    mutable sync::SpinLock m_lock;
    std::array<VmPage::List, NUM_QUEUES> m_queues TA_GUARDED(m_lock);
    std::array<std::atomic<usize>, NUM_QUEUES> m_sizes{};

    /// Both generation counters start equal: `mru - lru + 1` is the number of
    /// occupied slots. Only m_mrugen is read lock-free (by rotations());
    /// m_lrugen is touched solely under m_lock.
    u32 m_lrugen TA_GUARDED(m_lock) = 0;
    std::atomic<u32> m_mrugen{0};

    /// Value-initialized to the clock's epoch: this runs from PmNode's
    /// constructor before the platform clock is up; start_aging() resets it.
    TimePoint<> m_last_age_time TA_GUARDED(m_lock){};

    /// How often the thread rotates the ring, set when it starts.
    Duration m_aging_period TA_GUARDED(m_lock){Duration::zero()};

    std::atomic<bool> m_started{false};
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_PAGE_QUEUES_HPP
