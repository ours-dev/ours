/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_PM_ZONE_HPP
#define OURS_MM_PM_ZONE_HPP 1

#include <ours/lockdep.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/priv/admission.hpp>
#include <ours/mm/priv/frame_buddy.hpp>
#include <ours/node_mask.hpp>
#include <ours/sync/spin_lock.hpp>

#include <array>
#include <atomic>
#include <concepts>
#include <type_traits>
#include <utility>

#include <gktl/canary.hpp>
#include <gktl/range.hpp>
#include <ustl/collections/intrusive/slist.hpp>
#include <ustl/collections/static_vec.hpp>
#include <ustl/option.hpp>
#include <ustl/views/span.hpp>

namespace ours::mm {
/// The free blocks of one zone that one CPU keeps at hand, by order, the last
/// freed first. Reached by its CPU alone, with interrupts off; only
/// cached_frames() may be read from elsewhere.
///
/// The frames in it are free, and part of the zone's stock: they say so by
/// Role::PmmCache. They are not in the buddy's count.
template <usize NumOrders>
class alignas(PageFrame::ALIGNMENT) FramePcpuCache final {
  public:
    FramePcpuCache() = default;
    ~FramePcpuCache() = default;

    auto push_front(usize const order, PmFrame &frame) -> void {
        DEBUG_ASSERT(order < NumOrders, "order {} exceeds per-CPU frame cache limit", order);
        auto &bucket = m_buckets[order];
        frame.enter_cache(FrameCacheKey{});
        bucket.list.push_front(frame);
        bucket.count += 1;
        auto const next = m_cached_frames.load(std::memory_order_relaxed) + (usize{1} << order);
        m_cached_frames.store(next, std::memory_order_relaxed);
    }

    /// The block freed last, the one most likely still in this CPU's caches.
    [[nodiscard]]
    auto pop_front(usize const order) -> ustl::Option<PmFrame &> {
        DEBUG_ASSERT(order < NumOrders, "order {} exceeds per-CPU frame cache limit", order);
        auto const front = m_buckets[order].list.front();
        if (!front) {
            return ustl::NONE;
        }
        return take(order, front.value());
    }

    /// The block that has been here longest.
    [[nodiscard]]
    auto pop_back(usize const order) -> ustl::Option<PmFrame &> {
        DEBUG_ASSERT(order < NumOrders, "order {} exceeds per-CPU frame cache limit", order);
        auto &list = m_buckets[order].list;
        if (list.empty()) {
            return ustl::NONE;
        }
        return take(order, *--list.end());
    }

    [[nodiscard]]
    auto count(usize const order) const -> usize {
        DEBUG_ASSERT(order < NumOrders, "order {} exceeds per-CPU frame cache limit", order);
        return m_buckets[order].count;
    }

    [[nodiscard]]
    auto cached_frames() const -> usize {
        return m_cached_frames.load(std::memory_order_relaxed);
    }

  private:
    FramePcpuCache(FramePcpuCache const &) = delete ("its frames are linked into it");
    auto operator=(FramePcpuCache const &)
        -> FramePcpuCache & = delete ("its frames are linked into it");

    auto take(usize const order, PmFrame &frame) -> ustl::Option<PmFrame &> {
        frame.unlink();
        frame.leave_cache(FrameCacheKey{});
        m_buckets[order].count -= 1;
        auto const next = m_cached_frames.load(std::memory_order_relaxed) - (usize{1} << order);
        m_cached_frames.store(next, std::memory_order_relaxed);
        return ustl::some_ref(frame);
    }

    struct Bucket final {
        PmFrame::List list;
        usize count = 0;
    };

    std::array<Bucket, NumOrders> m_buckets{};
    std::atomic<usize> m_cached_frames{0};
};

/// `PmZone` describes a memory zone with a specific responsibility and
/// serves as the core component of the page frame allocator.
///
/// Its stock is its free frames: those its buddy holds, and those in a cache
/// on each CPU. num_free_frames() counts the first alone, in one load. So a
/// zone that admits a request by that count admits it, and one that does not
/// may still serve it from its caches (alloc_cached()).
class PmZone {
    using Self = PmZone;

  public:
    /// Highest block order served through the per-CPU frame cache in front of
    /// the buddy allocator (orders 0..3: 4 KiB through 32 KiB).
    constexpr static usize MAX_PCPU_CACHE_ORDER = 3;
    constexpr static usize NUM_PCPU_ORDERS = MAX_PCPU_CACHE_ORDER + 1;

    /// Frame budgets per CPU per order: refills and drains transfer one batch
    /// at a time so buddy lock acquisitions amortise across many allocations,
    /// while capping total cached frames per CPU per order.
    constexpr static usize PCPU_ORDER0_BATCH = 16;
    constexpr static usize PCPU_ORDER0_HIGH = 64;

    static constexpr auto pcpu_batch_blocks(usize const order) -> usize {
        auto const shifted = PCPU_ORDER0_BATCH >> order;
        if (shifted == 0) {
            return 1;
        }
        return shifted;
    }

    static constexpr auto pcpu_high_blocks(usize const order) -> usize {
        auto const shifted = PCPU_ORDER0_HIGH >> order;
        if (shifted < 2) {
            return 2;
        }
        return shifted;
    }

    /// Allocation and reclaim thresholds, ordered from lowest to highest.
    enum class Watermark : u32 {
        /// The admission floor intended for callers that cannot block.
        Min,

        /// The admission floor intended to preserve a reserve for nonblocking callers.
        Low,

        /// The reclaim target, separate from allocation admission.
        High,

        /// The number of thresholds stored for each zone.
        Count,
    };

    PmZone(NodeId, ZoneType, Pfn start_pfn, Pfn end_pfn, usize present_frame);

    ~PmZone();

    /// Cuts the memory of every node in |nodes| into zones, before any PmNode exists, and puts each
    /// in the table at its node and type. The types are laid end to end from the lowest usable PFN,
    /// each up to its |max_zone_pfn| entry (one per type, indexed by type; 0 for a type the
    /// platform has none of); a node's range cut to a type's bounds that is not empty is a zone.
    /// Each zone's structure is allocated from its own node's memory, which needs the node's number
    /// and not its PmNode. Called once, on the boot CPU, before the other CPUs run and before
    /// anything reads the table; nothing writes it afterwards.
    static auto create_all(ustl::views::Span<Pfn> max_zone_pfn, NodeMask const &nodes) -> void;

    /// The zone type whose physical PFN range contains |pfn|, derived from the
    /// bounds installed by create_all(). Above the highest populated zone,
    /// returns that highest populated zone type.
    [[nodiscard]]
    static auto zone_type_for_pfn(Pfn pfn) -> ZoneType;

    /// The zone of node |nid| and type |type|, or null when the node has no
    /// memory of that type.
    [[nodiscard]]
    static auto at(NodeId const nid, ZoneType const type) -> PmZone * {
        DEBUG_ASSERT(nid < MAX_NODES && std::to_underlying(type) < NR_ZONES_PER_NODE);
        return TABLE[nid][std::to_underlying(type)];
    }

    /// Node |nid|'s row of the table, by type, with null where it has no
    /// memory of a type.
    [[nodiscard]]
    static auto row(NodeId const nid) -> ustl::views::Span<PmZone *const> {
        DEBUG_ASSERT(nid < MAX_NODES);
        return {TABLE[nid].data(), TABLE[nid].size()};
    }

    /// Calls |f| on every zone of every node, each exactly once: node by node, each node's in type
    /// order. No lock: the table is filled by create_all() before anything walks it, and no zone is
    /// added or destroyed after. A node's fallback order does not serve: it lists the other nodes'
    /// zones too, so each zone would be counted once per node.
    template <typename F>
        requires std::invocable<F, PmZone &>
    static auto for_each(F &&f) -> void {
        for (auto const &row: TABLE) {
            for (auto *const zone: row) {
                if (zone) {
                    f(*zone);
                }
            }
        }
    }

    /// Whether this zone could serve an allocation of |order| from its free lists right now: a
    /// non-empty free list from |order| up. A snapshot under the zone lock, stale by the time the
    /// caller acts on it, so it is for choosing where to try, never a promise that the allocation
    /// will succeed.
    [[nodiscard]]
    auto contains(usize order) -> bool;

    /// The zone's layer of mm::alloc_frames(): takes a block of 2^|order|
    /// frames out of this zone's stock under the zone lock, or none if the
    /// zone cannot serve it. It chooses nothing and prepares nothing: which
    /// zone to ask is the node's decision, and zeroing is the caller's.
    [[nodiscard]]
    auto alloc_frames(usize order) -> ustl::Option<PmFrame &>;

    /// alloc_frames() for a request the zone does not admit by its buddy's count
    /// (admits(), whose arguments these are), when it does by its whole stock.
    ///
    /// Behavior: takes a block of |order| from this CPU's cache. Without one, the caches go back to
    /// the buddy and the zone is asked again: every CPU's when |blocking| is Yes, and this CPU's
    /// alone when No. None when the zone is short with its caches counted, or others took the
    /// frames.
    ///
    /// Pre:
    ///   - with Blocking::Yes, interrupts are on and the caller holds no spin lock: it waits for
    ///     the other CPUs to give their caches back.
    [[nodiscard]]
    auto alloc_cached(usize order, AdmissionPass pass, Blocking blocking, ZoneType highest)
        -> ustl::Option<PmFrame &>;

    /// The zone's layer of mm::free_frames(): puts a block this zone owns back into its stock; the
    /// order its head records says how much.
    auto free_frames(PmFrame &frame) -> void;

    /// Takes the frames [|start|, |end|) into the zone's stock, as the largest aligned blocks.
    ///
    /// Behavior: for frames that were never a block: memory the boot handoff gives the allocator,
    /// and memory the kernel gives up after boot.
    ///
    /// Pre:
    ///   - the range lies within the zone's span.
    auto adopt(Pfn start, Pfn end) -> void;

    /// Works out how many frames the machine holds back from allocation and gives every zone its
    /// share of it as three watermarks, then every zone's reserve against the zones above it on its
    /// node. The zone table's, like create_all() and for_each(): it touches every zone and no node.
    /// Later than create_all() because it needs numbers that cannot exist then: a zone's managed
    /// total is what is present minus what the boot allocator took, and the reservations are only
    /// counted once init_memmap() has walked them. Called from init_pmm() after the handoff, with
    /// nothing else running.
    static auto setup_all_watermarks() -> void;

    /// Allocates and initializes every zone's per-CPU frame cache once
    /// CpuLocal is ready (called from init_cache(), before APs start).
    static auto init_all_pcpu_caches() -> Status;

    /// Returns all frames held in the calling CPU's per-CPU cache for this
    /// zone back to the buddy allocator.
    auto drain_local_pcpu() -> void;

    /// Returns to the buddy what every CPU's cache holds of this zone.
    ///
    /// Behavior: interrupts the CPUs that hold any, and waits for them.
    ///
    /// Pre:
    ///   - interrupts are on, and the caller holds no spin lock.
    auto drain_every_pcpu() -> void;

    /// Drains the calling CPU's per-CPU frame caches across every zone (used
    /// on CPU offline so an offline CPU never strands cached frames).
    static auto drain_local_all_zones() -> void;

    /// How many frames this zone could hand out right now, counted out of the buddy's free lists
    /// under the zone lock. Exact as of the moment the lock is held, at the cost of taking the lock
    /// the allocation path wants; num_free_frames() reads the counter snapshot without it.
    [[nodiscard]]
    auto count_free_frames() -> usize;

    /// A zone's free memory as its buddy holds it: how many free blocks sit at
    /// each order, and how many frames are free. Which orders the free memory
    /// sits at is what shows whether freed blocks coalesce, so a block given
    /// back in parts, coalescing as it should, leaves the zone's profile equal
    /// to the one it found. For diagnostics and tests, not a hot path.
    class FreeBlockProfile {
      public:
        /// Free blocks of exactly |order|.
        [[nodiscard]]
        auto blocks(usize const order) const -> usize {
            return m_blocks[order];
        }

        /// Free frames, in blocks of every order.
        [[nodiscard]]
        auto frames() const -> usize {
            return m_frames;
        }

        /// This profile with one more free block of |order|: what the release
        /// of such a block leaves when it coalesces with nothing.
        [[nodiscard]]
        auto with_block(usize order) const -> FreeBlockProfile;

        auto operator==(FreeBlockProfile const &) const -> bool = default;

      private:
        friend class PmZone;
        FreeBlockProfile() = default;

        std::array<usize, FrameBuddy::NUM_ORDERS> m_blocks{};
        usize m_frames = 0;
    };

    /// This zone's free-block profile, read in one hold of the zone lock, so
    /// that the counts are of one moment: a block in mid-split or mid-merge on
    /// another CPU is never counted at two orders, or at none.
    [[nodiscard]]
    auto free_block_profile() -> FreeBlockProfile;

    FORCE_INLINE
    constexpr auto which_node() const -> NodeId {
        return m_nid;
    }

    FORCE_INLINE
    constexpr auto zone_type() const -> ZoneType {
        return m_type;
    }

    FORCE_INLINE
    auto present_frames() const -> usize {
        return m_present_frames.load(std::memory_order_relaxed);
    }

    /// Snapshot of this zone's buddy free-frame counter, read without the zone lock. Buddy
    /// transfers update the counter under the zone lock, so a lock-free reader can observe the
    /// previous count while a mutation is in progress; the value can change before the caller uses
    /// it and guarantees nothing about a later allocation. count_free_frames() counts the buddy
    /// lists under the zone lock instead.
    FORCE_INLINE
    auto num_free_frames() const -> usize {
        return m_free_frames.load(std::memory_order_relaxed);
    }

    /// The most frames one CPU's cache holds of this zone: pressure checks
    /// bound by it how far the buddy's count is below the whole stock.
    static constexpr auto max_pcpu_frames() -> usize {
        usize frames = 0;
        for (usize order = 0; order < NUM_PCPU_ORDERS; ++order) {
            frames += pcpu_high_blocks(order) << order;
        }
        return frames;
    }

    /// Whether per-CPU frame caches have been initialized for this zone.
    [[nodiscard]]
    auto pcpu_ready() const -> bool {
        return m_pcpu_ready.load(std::memory_order_acquire);
    }

    /// How many frames of this zone the CPUs' caches hold, read without a lock.
    ///
    /// Behavior: it reads a line of every CPU's, so it is asked only when the buddy's count alone
    /// does not decide, or by the watchdog and diagnostics.
    [[nodiscard]]
    auto num_pcpu_cached_frames() const -> usize;

    /// How many frames the buddy owns in this zone: everything present except what the boot
    /// allocator took before the buddy existed. Computed, not stored: it is read once at setup,
    /// never on a hot path, and a stored copy would be a third counter to keep in step with the two
    /// it derives from. The denominator the zone's watermarks are scaled by.
    FORCE_INLINE
    auto managed_frames() const -> usize {
        return m_present_frames.load(std::memory_order_relaxed) -
               m_reserved_frames.load(std::memory_order_relaxed);
    }

    /// managed_frames() as setup_all_watermarks() saw it: what the watermarks
    /// and the lowmem reserve were worked out from. Frames unwired since are in
    /// managed_frames() and not here.
    FORCE_INLINE
    constexpr auto scaled_frames() const -> usize {
        return m_scaled_frames;
    }

    FORCE_INLINE
    auto spanned_frames() const -> usize {
        return m_spanned_frames.load(std::memory_order_relaxed);
    }

    FORCE_INLINE
    auto reserved_frames() const -> usize {
        return m_reserved_frames.load(std::memory_order_relaxed);
    }

    /// Wires |frame|, a present frame of this zone taken before the buddy
    /// existed, into the reserved books: marks it Reserved and counts it in
    /// reserved_frames(), which managed_frames() and so the watermarks are
    /// worked out from. One call for the two, so that the flag and the count
    /// cannot disagree. Bring-up's alone (stamp_reserved_frames()),
    /// single-threaded.
    auto wire(PmFrame &frame) -> void {
        frame.mark_reserved(WireKey{});
        m_reserved_frames.fetch_add(1, std::memory_order_relaxed);
    }

    /// Takes |frame| off the reserved books, the flag and the count together:
    /// the kernel's `.init*` sections once boot is done, the boot image's
    /// frames once userboot has them (mm::unwire_frame()). The subtraction is
    /// atomic; the check before it is not, which is enough for frames that
    /// each have one owner unwiring them.
    auto unwire(PmFrame &frame) -> void {
        DEBUG_ASSERT(m_reserved_frames.load(std::memory_order_relaxed) != 0,
                     "more reserved frames unwired than were wired");
        frame.clear_reserved(WireKey{});
        m_reserved_frames.fetch_sub(1, std::memory_order_relaxed);
    }

    FORCE_INLINE
    constexpr auto start_pfn() const -> usize {
        return m_start_pfn;
    }

    FORCE_INLINE
    auto end_pfn() const -> usize {
        return m_start_pfn + m_spanned_frames.load(std::memory_order_relaxed);
    }

    /// How many frames this zone's free count has to stay at or above for an allocation held to
    /// |mark| to be admitted. Zero until setup_all_watermarks() has run, and zero admits
    /// everything, which is what every zone looks like for the whole of bring-up: there is nothing
    /// to hold memory back for before the allocator is serving anyone.
    [[nodiscard]]
    FORCE_INLINE
    constexpr auto watermark(Watermark const mark) const -> usize {
        switch (mark) {
            case Watermark::Min:
                return m_watermarks.min;
            case Watermark::Low:
                return m_watermarks.low;
            case Watermark::High:
            case Watermark::Count:
                break;
        }
        return m_watermarks.high;
    }

    /// Whether |order| frames can come out of this zone without taking its free count below |mark|.
    /// Reads the approximate free count rather than the exact one, so a zone known to be short can
    /// be passed over without taking its lock. The answer can be stale either way the moment it is
    /// returned, so it only chooses where to try: a wrong yes costs an allocation that dips a
    /// little below the line, a wrong no a walk to the next zone. It does not ask whether a block
    /// of |order| is actually free: that needs the zone lock, and contains() is the form of the
    /// question that pays for a definite answer.
    [[nodiscard]]
    FORCE_INLINE
    auto watermark_ok(usize const order, Watermark const mark) const -> bool {
        return mm::admits(num_free_frames(), order, watermark(mark));
    }

    /// Returns whether this zone may admit 2^|order| frames for a request in |pass| given
    /// |blocking| and |highest|.
    ///
    /// Behavior: compares this zone's free snapshot against its watermarks and lowmem reserve for
    /// |highest| without inspecting allocation flags.
    [[nodiscard]]
    FORCE_INLINE
    auto admits(usize const order, AdmissionPass const pass, Blocking const blocking,
                ZoneType const highest) const -> bool {
        return mm::admits(num_free_frames(), order, floor_of(pass, blocking, highest));
    }

    /// The frames of this zone held back from a request whose highest
    /// allowed zone type is |highest|: a share of what the zones above this
    /// one on the same node manage, up to |highest| (mm::lowmem_reserve()).
    /// Zero until setup_all_watermarks() has run, and for a |highest| at
    /// or below this zone's own type.
    [[nodiscard]]
    FORCE_INLINE
    auto lowmem_reserve(ZoneType const highest) const -> usize {
        return m_lowmem_reserve[std::to_underlying(highest)];
    }

    /// The Low pass's floor for a request that allows up to Normal, which is
    /// every request made today: Low plus this zone's reserve against such a
    /// request. With this many free frames or fewer the zone refuses such a
    /// request a single frame in the Low pass, since taking one would leave
    /// it below the floor.
    [[nodiscard]]
    FORCE_INLINE
    auto normal_low_floor() const -> usize {
        return watermark(Watermark::Low) + lowmem_reserve(ZoneType::Normal);
    }

    /// How many frames this zone is short of its high watermark, which is
    /// where reclaim stops; zero at or above it. One read of the free count,
    /// so the answer is of one moment.
    [[nodiscard]]
    FORCE_INLINE
    auto shortfall_to_high() const -> usize {
        auto const free = num_free_frames();
        auto const high = watermark(Watermark::High);
        if (free < high) {
            return high - free;
        }
        return 0;
    }

    /// The share of the memory above a zone that it keeps back: one frame in LOWMEM_RESERVE_RATIO.
    /// The same for every zone.
    constexpr static usize LOWMEM_RESERVE_RATIO = 256;

  private:
    PmZone(PmZone const &) = delete ("it owns its free frames");
    auto operator=(PmZone const &) -> PmZone & = delete ("it owns its free frames");

    enum class Flags : u32 {
        Initialized = 0_bit,
        Contiguous = 1_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

    /// Scales this zone's three watermarks out of the machine-wide reserve.
    ///
    /// |reserve_frames| is how many frames the machine holds back altogether
    /// and |managed_total| how many every zone manages between them, so this
    /// zone takes the share of the reserve that matches its share of the
    /// memory. Called once, by setup_all_watermarks(), while no CPU is
    /// allocating.
    auto setup_watermarks(usize reserve_frames, usize managed_total) -> void;

    /// Works out this zone's reserve against every highest zone type a
    /// request may allow, from the managed frames of the zones above it on
    /// its node. Called once, by setup_all_watermarks(), after every
    /// zone's managed count is final and while no CPU is allocating.
    auto setup_lowmem_reserve() -> void;

    /// Every zone, at its node and type; null where a node has no memory of a
    /// type. Written by create_all() alone. A fixed grid of every node the
    /// kernel can have by every type, so that a zone is found by its two
    /// numbers, and a zone added later would only fill a cell.
    static inline constinit std::array<std::array<PmZone *, NR_ZONES_PER_NODE>, MAX_NODES> TABLE{};

    gktl::Canary m_canary;
    char const *m_name;
    NodeId m_nid;

    /// The zone's state facts: set up (Initialized, set by the constructor),
    /// and a span with no hole (Contiguous, which nothing sets yet), for
    /// compaction and contiguous allocation to ask. Nothing reads them yet.
    [[maybe_unused]]
    Flags m_flags;

    /// Held with interrupts off, on the allocation and the free path alike: a frame freed from an
    /// interrupt must not meet the lock held underneath it. IrqSave and not PreemptDisable, because
    /// the PMM is used before there are threads to hold preemption off for. Under a
    /// CpuLocal::Pinned, which has interrupts off already, NoIrqSave.
    lockdep::Lock<sync::SpinLock> m_lock{lockdep::lock_class<struct PmZoneLock>};
    ZoneType m_type;

    Pfn m_start_pfn;

    /// Frames existing within the zone: spanned frames minus absent frames (those in holes).
    std::atomic<usize> m_present_frames;

    /// Free frames. Buddy mutations and their count deltas share the zone
    /// lock. The atomic snapshot can be read without acquiring the lock.
    std::atomic<usize> m_free_frames;

    std::atomic<usize> m_spanned_frames;

    std::atomic<usize> m_reserved_frames;

    Watermarks m_watermarks;

    /// scaled_frames(). Written once, by setup_watermarks().
    usize m_scaled_frames;

    /// By the highest zone type a request allows. Written once, by
    /// setup_lowmem_reserve(), and read without the zone lock after.
    std::array<usize, NR_ZONES_PER_NODE> m_lowmem_reserve;

    using PcpuCache = FramePcpuCache<NUM_PCPU_ORDERS>;
    CpuLocal::PerCpu<PcpuCache> m_frame_cache;
    std::atomic<bool> m_pcpu_ready{false};

    auto init_pcpu_cache() -> Status;

    /// The frames a request with these properties has to leave in the zone.
    [[nodiscard]]
    FORCE_INLINE
    auto floor_of(AdmissionPass const pass, Blocking const blocking, ZoneType const highest) const
        -> usize {
        return m_watermarks.floor(pass, blocking) + lowmem_reserve(highest);
    }

    /// Runs |move|, which changes what the buddy holds, under the zone lock.
    ///
    /// Behavior: sets |relieved| when the zone admits a single ordinary frame at Low after |move|
    /// and did not before it, without waking FrameWaiters itself. Used on IPI callbacks where
    /// waking must wait until the caller returns to normal thread context.
    template <typename Move>
    auto with_stock_no_relieve(Move &&move, bool &relieved) -> std::invoke_result_t<Move>;

    /// Runs |move|, which changes what the buddy holds, under the zone lock.
    ///
    /// Behavior: when the zone admits a single ordinary frame at Low after |move| and did not
    /// before it, a waiter is woken (FrameWaiters::relieve()), once the lock is let go. Every
    /// change of the buddy goes through here, so no return can leave a waiter asleep.
    template <typename Move>
    auto with_stock(Move &&move) -> std::invoke_result_t<Move>;

    /// Drains the calling CPU's cache into the buddy and reports whether that crossed Low.
    [[nodiscard]]
    auto drain_local_pcpu_no_relieve() -> bool;

    /// A block of 2^|order| frames out of the buddy, counted.
    TA_REQUIRES(m_lock)
    auto take_locked(usize order) -> ustl::Option<PmFrame &>;

    /// The block |frame| heads, of 2^|order| frames, into the buddy, counted.
    TA_REQUIRES(m_lock)
    auto give_locked(PmFrame &frame, usize order) -> void;

    /// Every block in |pcpu| into the buddy.
    TA_REQUIRES(m_lock)
    auto drain_locked(PcpuCache &pcpu) -> void;

    /// The zone's free lists. The buddy has no lock of its own and this zone is the only thing that
    /// reaches it: a second lock down there would serialise the same accesses twice and give the
    /// allocator two places to take a lock from, which is how a path that allocates and frees under
    /// one call deadlocks against itself. So PmZone serialises and the buddy does not, and every
    /// use of this member holds m_lock, except the constructor's, which gives it the zone's span
    /// before the zone is on any list another CPU could reach it through.
    FrameBuddy m_buddy TA_GUARDED(m_lock);
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_PM_ZONE_HPP
