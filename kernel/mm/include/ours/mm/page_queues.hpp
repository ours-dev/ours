/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_PAGE_QUEUES_HPP
#define OURS_MM_PAGE_QUEUES_HPP 1

#include <ours/chrono.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/types.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <utility>

#include <lockdep/lock_class.hpp>
#include <ustl/views/span.hpp>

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

    /// Maximum pages reconciled per shard lock acquisition during aging folds
    /// and reclaim scans so interrupts and VMO paths stay tightly bounded.
    static constexpr auto RECONCILE_BATCH_SIZE = 64_usize;

    /// Maximum candidate pages isolated for one VmCowPages owner in a single
    /// reclaim or zero-dedup batch. Matched to TlbShootdownBatch's targeted
    /// per-page flush ceiling (32) so one batch flushes in a single cross-CPU
    /// IPI without promoting to a full-aspace CR3 reload.
    static constexpr auto RECLAIM_BATCH_SIZE = 32_usize;

    /// Number of cache-line-aligned per-CPU queue shards. Each CPU files newly
    /// allocated pages into its own shard under a short spinlock, avoiding
    /// cross-CPU contention and mutex parking during concurrent page faults.
    static constexpr auto NUM_SHARDS = std::min<usize>(MAX_CPU, 64_usize);
    static_assert(NUM_SHARDS > 0 && NUM_SHARDS <= 255,
                  "NUM_SHARDS must fit in VmmBody::list_shard_plus_one");

    /// Which kind of queue a page is on, as callers outside see it: the
    /// generations of the reclaimable ring are one kind.
    enum class PageKind : u8 {
        None = 0,
        Pinned = 1,
        Anonymous = 2,
        AnonymousZeroFork = 3,
        Reclaimable = 4,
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

    /// The kind of queue |page| is on. Lock-free load from the page's atomic
    /// logical queue state.
    [[nodiscard]]
    auto kind_of(VmPage const &page) const -> PageKind;

    /// How many pages are on the queues of |kind|.
    [[nodiscard]]
    auto count(PageKind kind) const -> usize;

    /// How many pages currently sit physically in the reclaimable ring slot
    /// |age| generations behind the newest (0 is newest, NUM_RECLAIMABLE - 1 is
    /// oldest; 0 when |age| >= NUM_RECLAIMABLE).
    [[nodiscard]]
    auto generation_count(usize age) const -> usize;

    /// Takes |page| off whatever queue holds it and drops its backlink.
    ///
    /// This is the other half of the three setters above, and it is not
    /// optional: the setters record a raw `VmCowPages *` in the descriptor,
    /// so a page handed back to the buddy allocator while still queued would
    /// leave both a stale owner pointer and a list node pointing into a frame
    /// that has since been reused for something else.
    auto remove(VmPage *page) -> void;

    /// Removes every page in |pages| from its queue and clears its backlink,
    /// coalescing consecutive pages that sit in the same shard under a single
    /// shard lock acquisition.
    auto remove_batch(ustl::views::Span<VmPage *const> pages) -> void;

    /// Lock-free refresh of |page| into the newest generation, if it is
    /// reclaimable and older than the newest generation. Does not acquire
    /// m_lock or touch intrusive lists; physical list migration is deferred to
    /// bounded reconcile passes in aging and reclaim.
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
    auto rotations() const -> u64 {
        return m_mrugen.load(std::memory_order_relaxed);
    }

  private:
    static constexpr u32 LOGICAL_KIND_BITS = 4;
    static constexpr u64 LOGICAL_KIND_MASK = (u64{1} << LOGICAL_KIND_BITS) - 1;
    static_assert(std::to_underlying(PageKind::Reclaimable) <= LOGICAL_KIND_MASK,
                  "PageKind must fit in LOGICAL_KIND_BITS");

    [[nodiscard]]
    static constexpr auto encode_logical(PageKind const kind, u64 const gen) noexcept -> u64 {
        return (gen << LOGICAL_KIND_BITS) | static_cast<u64>(std::to_underlying(kind));
    }

    [[nodiscard]]
    static constexpr auto decode_kind(u64 const raw) noexcept -> PageKind {
        return static_cast<PageKind>(raw & LOGICAL_KIND_MASK);
    }

    [[nodiscard]]
    static constexpr auto decode_gen(u64 const raw) noexcept -> u64 {
        return raw >> LOGICAL_KIND_BITS;
    }

    [[nodiscard]]
    static auto atomic_logical(page::VmmBody &vmm) noexcept -> std::atomic_ref<u64> {
        return std::atomic_ref<u64>(vmm.logical_queue);
    }

    [[nodiscard]]
    static auto load_logical(page::VmmBody const &vmm) noexcept -> u64 {
        return std::atomic_ref<u64>(vmm.logical_queue).load(std::memory_order_acquire);
    }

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

    /// A batch of reclaimable or zero-fork pages and the reference to their
    /// shared owner; defined where VmCowPages is complete.
    struct CandidateBatch;

    /// The aging thread's loop: sleeps until the next rotation deadline,
    /// harvests accessed bits, and advances the ring by one generation.
    auto run_aging() -> void;

    /// Collects up to |max_items| (capped at RECLAIM_BATCH_SIZE) oldest
    /// reclaimable pages belonging to one live owner into |out|, or returns
    /// false when none remain. Pages whose logical generation was bumped
    /// lock-free by mark_accessed() are lazily promoted in bounded batches.
    auto oldest_reclaimable_batch(usize max_items, CandidateBatch *out) -> bool;

    /// Collects up to |max_items| (capped at RECLAIM_BATCH_SIZE) oldest pages
    /// on the zero-fork queue belonging to one live owner into |out|.
    auto oldest_zero_fork_batch(usize max_items, CandidateBatch *out) -> bool;

    /// Spelled out rather than routed through queue_index(): an inline member
    /// function's body is only compiled at the closing brace of the class, so
    /// it cannot be constant-evaluated by a static data member initializer
    /// that appears in the same class.
    static constexpr auto NUM_QUEUES = std::to_underlying(QueueType::NumTypes);

    struct alignas(PageFrame::ALIGNMENT) Shard {
        Shard() = default;
        mutable lockdep::Lock<sync::SpinLock> lock{
            lockdep::lock_class<struct PageQueuesShardLock, lockdep::ValidationOptions::Leaf>()};
        std::array<VmPage::List, NUM_QUEUES> queues TA_GUARDED(lock);
        std::array<std::atomic<usize>, NUM_QUEUES> sizes{};
    };

    /// Up to |max_items| pages of |list| belonging to the first live owner
    /// whose reference can be adopted, into |out|.
    static auto adopt_batch_locked(VmPage::List &list, usize max_items, CandidateBatch *out)
        -> bool;

    auto set_queue_backlink(VmPage *page, VmCowPages *object, PgOff pgoff, QueueType slot,
                            PageKind kind, bool use_mru_gen) -> void;

    /// Detaches |page| from |shard|'s physical list using vmm.list_queue and
    /// marks list_queue unqueued. Does not touch vmm.logical_queue or backlink.
    static auto dequeue_locked(Shard &shard, VmPage *page) -> void;

    /// Lock-free refresh of |page| to monotonic generation |mru|. Returns true
    /// iff |page| is currently filed as Reclaimable.
    [[nodiscard]]
    static auto mark_accessed_at(VmPage *page, u64 mru) -> bool;

    enum class AgeReason : u8 {
        Timeout,
        Manual,
    };
    friend auto to_string(AgeReason) -> char const *;

    /// Moves every reclaimable page of this node that a user mapping used since
    /// the last harvest to the newest generation, walking only source-backed
    /// objects' reverse mappings (VmCowPages::harvest_all_reclaimable_accessed()),
    /// and clears those accessed bits. Another node's pages are left with their
    /// bits for that node's own thread. How many bits it cleared.
    auto harvest_accessed() -> usize;

    /// What harvest_accessed() answers for one leaf: true iff at least one page
    /// of the leaf belongs to this node and is Reclaimable, after refreshing
    /// its generation lock-free.
    auto take_accessed(PhysAddr pa, usize size) -> bool;

    /// Ages every reclaimable page by one generation.
    ///
    /// When the ring is full, drains the oldest slot across all shards in
    /// bounded batches (promoting accessed pages and folding unaccessed ones
    /// into the next generation) before advancing m_lrugen and m_mrugen.
    auto rotate_reclaimable_queues(AgeReason reason) -> void;

    /// When the thread rotates next: a period after the last rotation, the
    /// thread's or rotate()'s.
    auto next_rotation_due() const -> TimePoint<>;

    static constexpr auto queue_index(QueueType type) -> usize {
        return std::to_underlying(type);
    }

    /// The ring slot holding generation |gen|.
    static constexpr auto reclaimable_queue(u64 gen) -> QueueType {
        return QueueType(std::to_underlying(QueueType::ReclaimableStart) + gen % NUM_RECLAIMABLE);
    }

    [[nodiscard]]
    static auto current_shard_index() -> usize;

    /// Serializes rotations and guards m_last_age_time / m_aging_period.
    /// Lock order: m_aging_lock -> m_shards[s].lock (never two shards at once).
    mutable lockdep::Lock<sync::Mutex> m_aging_lock{
        lockdep::lock_class<struct PageQueuesAgingLock>()};

    std::array<Shard, NUM_SHARDS> m_shards;

    /// Monotonic generation bounds: live generations are [m_lrugen, m_mrugen],
    /// so `(m_mrugen - m_lrugen) + 1 <= NUM_RECLAIMABLE`. Written only under
    /// m_aging_lock (`m_lrugen` stored before `m_mrugen` on full-ring fold)
    /// and read lock-free with acquire ordering.
    std::atomic<u64> m_lrugen{0};
    std::atomic<u64> m_mrugen{0};

    /// Round-robin cursors spreading reclaim and zero-dedup scans across shards.
    std::atomic<usize> m_reclaim_cursor{0};
    std::atomic<usize> m_zero_fork_cursor{0};

    /// Value-initialized to the clock's epoch: this runs from PmNode's
    /// constructor before the platform clock is up; start_aging() resets it.
    TimePoint<> m_last_age_time TA_GUARDED(m_aging_lock){};

    /// How often the thread rotates the ring, set when it starts.
    Duration m_aging_period TA_GUARDED(m_aging_lock){Duration::zero()};

    std::atomic<bool> m_started{false};
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_PAGE_QUEUES_HPP
