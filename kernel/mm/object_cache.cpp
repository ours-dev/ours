#include <ours/lockdep.hpp>
#include <ours/mm/early_mem.hpp>
#include <ours/mm/node_table.hpp>
#include <ours/mm/object_cache.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/sync/local_lock.hpp>
#include <ours/task/auto_preempt_disabler.hpp>

#include <cstring>

#include <gktl/counter.hpp>
#include <gktl/defer.hpp>
#include <heap/new.hpp>
#include <logz4/log.hpp>
#include <ustl/lazy_init.hpp>

namespace ours::mm {
namespace {
    GKTL_COUNTER(OBJECT_CACHE_FREE_SLOW_PATH, "mem.object_cache.free.slow_path");
    GKTL_COUNTER(OBJECT_CACHE_FREE_FAST_PATH, "mem.object_cache.free.fast_path");
    GKTL_COUNTER(OBJECT_CACHE_ALLOCATE_SLOW_PATH, "mem.object_cache.allocate.slow_path");
    GKTL_COUNTER(OBJECT_CACHE_ALLOCATE_FAST_PATH, "mem.object_cache.allocate.fast_path");

    MemCache *SELF_CACHE;

    MemCache *NODE_CACHE;

    /// Permanent storage for the two bootstrap caches (SELF_CACHE and
    /// NODE_CACHE). Must not live in INIT_DATA: both stay linked in
    /// GLOBAL_CACHES and serve every MemCache::create()/destroy() for the
    /// entire lifetime of the kernel, long after EarlyMem::reclaim_init_area()
    /// returns `.init.data` to the buddy allocator.
    ustl::LazyInit<MemCache> BOOTSTRAP_SELF_CACHE;

    ustl::LazyInit<MemCache> BOOTSTRAP_NODE_CACHE;

    constexpr usize CACHE_LINE_SIZE = 64;

    u32 SLAB_MIN_ORDER;
    u32 SLAB_MAX_ORDER;
    u32 SLAB_MIN_OBJECTS;

    /// How many objects of |size| bytes fit in a block of 2^|order| pages.
    ///
    /// The block is 2^|order| pages, not |order| pages -- the two differ for
    /// every order but one, and at order 0 the wrong form yields zero objects,
    /// which would make every slab look full the moment it was created.
    FORCE_INLINE
    auto calculate_order_objects(u32 order, u32 size) -> u32 {
        return static_cast<u32>(((usize{1} << order) << PAGE_SHIFT) / size);
    }

    /// The smallest page order whose block is at least |nr_bytes| long.
    ///
    /// get_order() counts frames, not bytes (see pmm.hpp), so the conversion
    /// has to happen here. Feeding it a byte count directly overstates the
    /// order by PAGE_SHIFT and asks the buddy allocator for thousands of pages
    /// to hold a handful of small objects.
    FORCE_INLINE
    auto order_for_bytes(u32 nr_bytes) -> u32 {
        auto const nr_frames = ustl::round_up(usize(nr_bytes), usize(PAGE_SIZE)) >> PAGE_SHIFT;
        return static_cast<u32>(get_order(nr_frames));
    }

    auto calculate_order(u32 size) -> u32 {
        auto min_objects = SLAB_MIN_OBJECTS;
        if (!min_objects) {
            auto const nr_cpus = Cpu::num_present_cpus();
            min_objects = static_cast<u32>(sizeof(usize) * ustl::bit_ceil(nr_cpus));
        }
        auto max_objects = std::max<u32>(calculate_order_objects(SLAB_MAX_ORDER, size), 1);
        min_objects = std::min(min_objects, max_objects);

        // TODO(SmallHuaZi): incomplete -- the best order would be found by
        // trying candidates between min_order and SLAB_MAX_ORDER. This
        // returns the lower bound it just computed.
        //
        // Note that SLAB_MIN_ORDER/SLAB_MAX_ORDER/SLAB_MIN_OBJECTS are
        // never assigned anywhere yet, so they are all zero: max_objects caps
        // at one page's worth and every slab comes out order 0. That is a safe
        // place to sit, and raising SLAB_MAX_ORDER later is survivable because
        // the allocator stamps the tails of every block it hands out
        // (PmFrame::make_block()), which kfree's walk back to the head needs.
        return std::max<u32>(SLAB_MIN_ORDER, order_for_bytes(min_objects * size));
    }

    /// Alignment implied by Options::CacheAlign for an object of |size| bytes:
    /// full cache-line alignment for objects above half a line, and a power-of-
    /// two divisor for smaller objects so they pack without straddling a line.
    auto cache_line_align_for(usize const size) -> usize {
        usize align = CACHE_LINE_SIZE;
        while (size <= align / 2 && align > alignof(usize)) {
            align /= 2;
        }
        return align;
    }

    auto resolve_align(usize const align) -> u32 {
        if (align != 0) {
            return static_cast<u32>(align);
        }
        return static_cast<u32>(alignof(usize));
    }

    /// Reads the next-object link stored at |next_offset| inside a free object
    /// without violating strict aliasing on arbitrary reclaimed object storage.
    FORCE_INLINE
    auto read_free_link(void const *object, usize next_offset) -> void * {
        void *next = nullptr;
        std::memcpy(&next, static_cast<u8 const *>(object) + next_offset, sizeof(next));
        return next;
    }

    /// Writes |next| into the free-list link slot at |next_offset| inside a
    /// free object without violating strict aliasing.
    FORCE_INLINE
    auto write_free_link(void *object, usize next_offset, void *next) -> void {
        std::memcpy(static_cast<u8 *>(object) + next_offset, &next, sizeof(next));
    }
} // namespace

/// Private operations on a frame currently backing a slab.
///
/// Kept inside MemCache so NodeCache and MemCache pointers stay strongly typed
/// rather than leaking as void * across a separate header.
class MemCache::SlabHandle final {
  public:
    using Body = page::SlabBody;

    SlabHandle() = delete;

    [[nodiscard]]
    static auto create(MemCache &owner, NodeCache &node_cache, Gaf alloc_flags, usize order,
                       usize size, usize next_offset, NodeId nid) -> Slab * {
        auto const allocated = mm::alloc_frames(alloc_flags, order, nid);
        if (!allocated) {
            return nullptr;
        }
        auto *const frame = *allocated;

        // Claim the fresh frame for the slab role: clears the payload and stamps
        // the tag in one step.
        frame->become<Body>();
        if (auto const status = init(frame, owner, node_cache, size, next_offset);
            Status::Ok != status) {
            // Handed back still tagged Slab; only buddy's insert_frame() marks
            // Role::Pmm under the zone lock.
            mm::free_frames(frame);
            return nullptr;
        }

        frame->get();
        return frame;
    }

    static auto destroy(Slab *slab) -> void {
        DEBUG_ASSERT(slab->as<Body>().num_inuse == 0);
        DEBUG_ASSERT(!slab->is_linked());

        slab->put();
        // Handed back still tagged Slab: FrameBuddy::is_mergeable() reads
        // Role::Pmm as "on my free list", so only insert_frame() under the zone
        // lock may stamp Role::Pmm.
        mm::free_frames(slab);
    }

    [[nodiscard]]
    static auto pop_object(Slab *slab) -> void * {
        auto &body = slab->as<Body>();
        auto *const object = body.free_head;
        if (!object) {
            return nullptr;
        }

        // The free list threads through the objects themselves, null at the end.
        body.free_head = read_free_link(object, body.next_offset);
        body.num_inuse += 1;
        return object;
    }

    static auto push_object(Slab *slab, void *object) -> void {
        auto &body = slab->as<Body>();
        write_free_link(object, body.next_offset, body.free_head);
        body.free_head = object;
        body.num_inuse -= 1;
    }

    [[nodiscard]] FORCE_INLINE
    static auto has_object(Slab const *slab) -> bool {
        return slab->as<Body>().free_head != nullptr;
    }

    [[nodiscard]] FORCE_INLINE
    static auto is_empty(Slab const *slab) -> bool {
        return slab->as<Body>().num_inuse == 0;
    }

    [[nodiscard]] FORCE_INLINE
    static auto state(Slab const *slab) -> page::SlabState {
        return slab->as<Body>().state;
    }

    FORCE_INLINE
    static auto set_state(Slab *slab, page::SlabState const state) -> void {
        slab->as<Body>().state = state;
    }

    [[nodiscard]] FORCE_INLINE
    static auto owner(Slab const *slab) -> MemCache * {
        return static_cast<MemCache *>(slab->as<Body>().owner);
    }

    [[nodiscard]] FORCE_INLINE
    static auto node_cache(Slab const *slab) -> NodeCache * {
        return static_cast<NodeCache *>(slab->as<Body>().node_cache);
    }

  private:
    static auto init(Slab *slab, MemCache &owner, NodeCache &node_cache, usize size,
                     usize next_offset) -> Status {
        DEBUG_ASSERT(next_offset + sizeof(void *) <= size,
                     "the free-list pointer does not fit inside an object");

        auto &body = slab->as<Body>();
        body.owner = &owner;
        body.node_cache = &node_cache;
        body.next_offset = static_cast<u16>(next_offset);
        body.state = page::SlabState::Active;

        auto const capacity = slab->phys_size() / size;
        if (!capacity) {
            return Status::InvArgs;
        }

        // Thread the free list through the objects themselves, walking back to
        // front so the head ends up being the lowest address.
        auto *const base = reinterpret_cast<u8 *>(frame_to_virt(slab));
        void *head = nullptr;
        for (auto i = capacity; i-- > 0;) {
            auto *const object = base + (i * size);
            write_free_link(object, next_offset, head);
            head = object;
        }

        body.free_head = head;
        body.num_objects = static_cast<u16>(capacity);
        body.num_inuse = 0;
        return Status::Ok;
    }
};

/// The shared pool of partially used slabs for one NUMA node, and the lock that
/// governs every slab belonging to that node.
///
/// Every mutation of a slab -- its free list, its lifecycle state, and its
/// partial-list membership -- happens under the lock of the NodeCache recorded
/// in the slab itself. Lock ordering is always CpuCache::m_lock (LocalLock,
/// IrqSave) -> NodeCache::m_lock (SpinLock, IrqSave), never the reverse.
class MemCache::NodeCache final {
  public:
    static auto on_mem_cache_init(MemCache &cache) -> Status;
    static auto on_mem_cache_free(MemCache &cache) -> void;

    /// Pops one object from an Active slab owned by this NodeCache. Called
    /// while the caller holds CpuCache::m_lock (IrqSave) so no IRQ on that CPU
    /// can touch |slab| concurrently. When the slab runs out of objects, it
    /// transitions Active -> Full under m_lock and sets |*exhausted| so the
    /// caller clears CpuCache::m_active before releasing LocalLock.
    [[nodiscard]]
    auto take_from_active(Slab *slab, bool *exhausted) -> void *;

    /// Detaches one partial slab from this node and pops its first object in
    /// one lock hold. If objects remain, the slab transitions Partial -> Active
    /// and is returned in |*out_slab| for installation into CpuCache::m_active;
    /// if exhausted, it transitions Partial -> Full and |*out_slab| stays null.
    [[nodiscard]]
    auto take_partial_object(Slab **out_slab) -> void *;

    /// Pops one object directly from the head partial slab without installing
    /// it into any CpuCache (used for remote-node allocations).
    [[nodiscard]]
    auto take_object_direct() -> void *;

    /// Transitions an unlinked Active slab (displaced from CpuCache or freshly
    /// created for a remote node) into Partial, or returns it for lock-free
    /// destruction if it became empty while we already hold enough partials.
    [[nodiscard]]
    auto park_active(Slab *slab, u32 min_partial) -> Slab *;

    /// Returns |object| to |host| under this NodeCache's lock and applies the
    /// SlabState transition. Returns |host| when it should be destroyed outside
    /// the lock, or null otherwise.
    [[nodiscard]]
    auto return_object(Slab *host, void *object, u32 min_partial) -> Slab *;

    /// Detaches one partial slab for teardown without allocating an object.
    [[nodiscard]]
    auto drain_one_partial() -> Slab *;

  private:
    /// Held with interrupts off on refill and free alike: CpuCache above it is
    /// already IrqSave, and an interrupt freeing into this pool must not meet
    /// m_lock held on the same CPU.
    sync::SpinLock m_lock;
    Slab::List m_partials TA_GUARDED(m_lock);
    usize m_num_partials TA_GUARDED(m_lock) = 0;

    /// NodeCaches for NODE_CACHE itself, which cannot allocate its own during
    /// bootstrap.
    static NodeCache BOOTSTRAP[MAX_NODES];

    [[nodiscard]]
    static auto is_bootstrap(NodeCache const *cache) -> bool {
        return cache >= &BOOTSTRAP[0] && cache < &BOOTSTRAP[MAX_NODES];
    }
};

MemCache::NodeCache MemCache::NodeCache::BOOTSTRAP[MAX_NODES];

auto MemCache::NodeCache::take_from_active(Slab *slab, bool *exhausted) -> void * {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};

    DEBUG_ASSERT(SlabHandle::node_cache(slab) == this, "slab locked under wrong NodeCache");
    DEBUG_ASSERT(SlabHandle::state(slab) == page::SlabState::Active,
                 "active slot holds a non-active slab");
    DEBUG_ASSERT(!slab->is_linked(), "active slab must not be on a partial list");

    auto *const object = SlabHandle::pop_object(slab);
    DEBUG_ASSERT(object, "active slab had no free objects");
    if (!SlabHandle::has_object(slab)) {
        SlabHandle::set_state(slab, page::SlabState::Full);
        *exhausted = true;
    } else {
        *exhausted = false;
    }
    return object;
}

auto MemCache::NodeCache::take_partial_object(Slab **out_slab) -> void * {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};

    auto front = m_partials.front();
    if (!front) {
        *out_slab = nullptr;
        return nullptr;
    }

    auto *const slab = &*front;
    m_partials.pop_front();
    m_num_partials -= 1;

    DEBUG_ASSERT(SlabHandle::node_cache(slab) == this, "partial slab belongs to another NodeCache");
    DEBUG_ASSERT(SlabHandle::state(slab) == page::SlabState::Partial,
                 "partial list contains a non-partial slab");

    auto *const object = SlabHandle::pop_object(slab);
    DEBUG_ASSERT(object, "a slab off the partial list had nothing to give");

    if (!SlabHandle::has_object(slab)) {
        SlabHandle::set_state(slab, page::SlabState::Full);
        *out_slab = nullptr;
    } else {
        SlabHandle::set_state(slab, page::SlabState::Active);
        *out_slab = slab;
    }
    return object;
}

auto MemCache::NodeCache::take_object_direct() -> void * {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};

    auto front = m_partials.front();
    if (!front) {
        return nullptr;
    }

    auto *const slab = &*front;
    DEBUG_ASSERT(SlabHandle::node_cache(slab) == this, "partial slab belongs to another NodeCache");
    DEBUG_ASSERT(SlabHandle::state(slab) == page::SlabState::Partial,
                 "partial list contains a non-partial slab");

    auto *const object = SlabHandle::pop_object(slab);
    DEBUG_ASSERT(object, "a slab on the partial list had nothing to give");

    if (!SlabHandle::has_object(slab)) {
        m_partials.pop_front();
        m_num_partials -= 1;
        SlabHandle::set_state(slab, page::SlabState::Full);
    }
    return object;
}

auto MemCache::NodeCache::park_active(Slab *slab, u32 const min_partial) -> Slab * {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};

    DEBUG_ASSERT(SlabHandle::node_cache(slab) == this, "parking slab onto wrong NodeCache");
    DEBUG_ASSERT(SlabHandle::state(slab) == page::SlabState::Active,
                 "only an active slab can be parked");
    DEBUG_ASSERT(!slab->is_linked(), "active slab must not already be linked");

    if (SlabHandle::is_empty(slab) && m_num_partials >= min_partial) {
        return slab;
    }

    SlabHandle::set_state(slab, page::SlabState::Partial);
    m_partials.push_back(*slab);
    m_num_partials += 1;
    return nullptr;
}

auto MemCache::NodeCache::return_object(Slab *host, void *object, u32 const min_partial) -> Slab * {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};

    DEBUG_ASSERT(SlabHandle::node_cache(host) == this, "freeing slab under wrong NodeCache");

    SlabHandle::push_object(host, object);

    switch (SlabHandle::state(host)) {
        case page::SlabState::Active:
            // Still owned by a CPU's active slot: keep it alive even if empty
            // so the next local allocation reuses it hot.
            DEBUG_ASSERT(!host->is_linked(), "active slab must not be linked");
            return nullptr;

        case page::SlabState::Full:
            DEBUG_ASSERT(!host->is_linked(), "full slab must not be linked");
            if (SlabHandle::is_empty(host) && m_num_partials >= min_partial) {
                // Single-object slab (e.g., 4 KiB class) transitions directly
                // from Full to empty; release it rather than accumulating it on
                // the partial list indefinitely.
                return host;
            }
            SlabHandle::set_state(host, page::SlabState::Partial);
            m_partials.push_back(*host);
            m_num_partials += 1;
            return nullptr;

        case page::SlabState::Partial:
            DEBUG_ASSERT(host->is_linked(), "partial slab must be linked");
            if (SlabHandle::is_empty(host) && m_num_partials > min_partial) {
                host->unlink();
                m_num_partials -= 1;
                return host;
            }
            return nullptr;
    }
    DEBUG_ASSERT(false, "invalid slab state");
    return nullptr;
}

auto MemCache::NodeCache::drain_one_partial() -> Slab * {
    Guard<sync::SpinLock, IrqSave> guard{m_lock};

    auto front = m_partials.front();
    if (!front) {
        return nullptr;
    }

    auto *const slab = &*front;
    m_partials.pop_front();
    m_num_partials -= 1;
    return slab;
}

auto MemCache::NodeCache::on_mem_cache_init(MemCache &cache) -> Status {
    // The node cache is brought up on static storage; everything afterwards,
    // the self-cache included, allocates through it normally.
    auto const bootstrapping = &cache == NODE_CACHE;

    auto const &node = SLAB_NODES;
    for (usize nid = 0; nid < node.size(); ++nid) {
        if (!node.test(nid)) {
            continue;
        }

        if (bootstrapping) {
            cache.m_node_caches[nid] = &BOOTSTRAP[nid];
            continue;
        }

        auto *const storage = NODE_CACHE->allocate(cache.m_alloc_flags, static_cast<NodeId>(nid));
        if (!storage) {
            on_mem_cache_free(cache);
            return Status::NoMemory;
        }

        cache.m_node_caches[nid] = new (storage) NodeCache();
    }

    return Status::Ok;
}

auto MemCache::NodeCache::on_mem_cache_free(MemCache &cache) -> void {
    // Cleared as we go: this runs both from on_mem_cache_init's failure path
    // and again from ~MemCache, and the second pass would otherwise free every
    // pointer a second time.
    for (auto &node_cache: cache.m_node_caches) {
        if (!node_cache) {
            continue;
        }

        // Drain the pool first: those slabs are reachable from nowhere else,
        // so letting the NodeCache go without them leaks the frames.
        while (auto *const slab = node_cache->drain_one_partial()) {
            SlabHandle::destroy(slab);
        }

        // The bootstrap NodeCaches are static storage; they were never
        // allocated and must not be handed to the allocator.
        if (!is_bootstrap(node_cache)) {
            node_cache->~NodeCache();
            NODE_CACHE->free(node_cache);
        }
        node_cache = nullptr;
    }
}

/// Per-CPU active slab slot.
///
/// Only holds one local-node slab at a time. There is no per-CPU partial list:
/// keeping list membership under NodeCache::m_lock alone avoids cross-lock
/// races between a CPU unlinking a full slab and another CPU parking it on
/// free.
class MemCache::CpuCache final {
  public:
    static auto on_mem_cache_init(MemCache &cache) -> Status;
    static auto on_mem_cache_free(MemCache &cache) -> void;

    /// Fast path: allocates one object from the active slab while holding
    /// m_lock (IrqSave) across the check, NodeCache::take_from_active(), and
    /// clearing m_active on exhaustion. Returns null if no active slab is
    /// installed.
    [[nodiscard]]
    auto allocate_from_active() -> void *;

    /// Takes |slab| as the active one and returns whichever slab it displaced,
    /// for the caller to park onto its own NodeCache outside m_lock.
    [[nodiscard]]
    auto install_active(Slab *slab) -> Slab *;

  private:
    [[no_unique_address]]
    sync::LocalLock m_lock;
    Slab *m_active TA_GUARDED(m_lock) = nullptr;
};

auto MemCache::CpuCache::on_mem_cache_init(MemCache &cache) -> Status {
    auto cpu_cache = CpuLocal::allocate<CpuCache>(1, alignof(CpuCache));
    if (!cpu_cache) {
        return Status::NoMemory;
    }

    cache.m_cpu_caches = ustl::move(cpu_cache);
    return Status::Ok;
}

auto MemCache::CpuCache::on_mem_cache_free(MemCache &cache) -> void {
    if (!cache.m_cpu_caches) {
        return;
    }

    // A cpu's active slab is on no list, so once the per-cpu areas are gone
    // nothing refers to it any more. Hand the frames back before that happens.
    cache.m_cpu_caches.for_each([](CpuNum, CpuCache &self) {
        Guard<sync::LocalLock, IrqSave> guard{self.m_lock};
        if (self.m_active) {
            SlabHandle::destroy(self.m_active);
            self.m_active = nullptr;
        }
    });

    CpuLocal::free(ustl::move(cache.m_cpu_caches));
}

auto MemCache::CpuCache::allocate_from_active() -> void * {
    Guard<sync::LocalLock, IrqSave> guard{m_lock};
    if (!m_active) {
        return nullptr;
    }

    auto exhausted = false;
    auto *const node_cache = SlabHandle::node_cache(m_active);
    auto *const object = node_cache->take_from_active(m_active, &exhausted);
    if (exhausted) {
        m_active = nullptr;
    }
    return object;
}

auto MemCache::CpuCache::install_active(Slab *slab) -> Slab * {
    Guard<sync::LocalLock, IrqSave> guard{m_lock};
    Slab *displaced = nullptr;
    if (m_active != slab) {
        displaced = m_active;
    }
    m_active = slab;
    return displaced;
}

constexpr static auto MAX_PARTIAL_SLABS = 8U;

constexpr static auto MIN_PARTIAL_SLABS = 4U;

sync::Mutex MemCache::CACHE_LOCK;
MemCache::List MemCache::GLOBAL_CACHES;
NodeMask MemCache::SLAB_NODES;

MemCache::MemCache(char const *name, usize size, usize align, Options options)
    // Initializer order follows the member declaration order in the header.
    //
    // Everything compute_layout() derives is zeroed here rather than left
    // indeterminate.
    : m_name(name)
    , m_options(options)
    , m_phys_size(0)
    , m_user_size(static_cast<u32>(size))
    , m_next_offset(0)
    , m_user_align(resolve_align(align))
    , m_min_partial(MIN_PARTIAL_SLABS)
    , m_num_objects(0)
    , m_order(0)
    , m_min_num_objects(0)
    , m_min_order(0)
    , m_alloc_flags()
    // std::array of raw pointers: without this the entries are indeterminate,
    // and ~MemCache walks every one of them and frees it.
    , m_node_caches{} {
    // Every MemCache instance's storage comes from the self-cache, so the
    // refcount machinery must reclaim it there instead of `delete`.
    set_deallocate(&Self::reclaim_storage);
}

auto MemCache::reclaim_storage(void *pointer) noexcept -> void {
    SELF_CACHE->free(pointer);
}

MemCache::~MemCache() noexcept {
    {
        Guard guard{CACHE_LOCK};
        if (m_managed_hook.is_linked()) {
            GLOBAL_CACHES.erase(*this);
        }
    }
    CpuCache::on_mem_cache_free(*this);
    NodeCache::on_mem_cache_free(*this);
}

auto MemCache::init() -> Status {
    SELF_CACHE = BOOTSTRAP_SELF_CACHE.data();
    NODE_CACHE = BOOTSTRAP_NODE_CACHE.data();

    // Initialize the nodemask to nodes which have normal memory.
    for_each_nid(NodeState::Memory, [](NodeId nid) { SLAB_NODES.set(nid); });

    if (auto const status =
            Self::create_boot(*NODE_CACHE, "cache:node", sizeof(NodeCache), 0, Options::CacheAlign);
        Status::Ok != status) {
        return status;
    }
    return Self::create_boot(*SELF_CACHE, "cache:self", sizeof(MemCache), 0, Options::CacheAlign);
}

auto MemCache::compute_layout() -> Status {
    constexpr auto WORD_SIZE = sizeof(void *);

    usize align = m_user_align;
    if (!!(m_options & Options::CacheAlign)) {
        align = std::max(align, cache_line_align_for(m_user_size));
    }
    m_user_align = static_cast<u32>(align);

    // At least keep a size of one pointer for the intrusive free link.
    usize phys_size = ustl::round_up(usize{m_user_size}, WORD_SIZE);

    // A free object holds the free-list pointer near its middle, inside the
    // object itself. The middle rather than offset 0 so a stray write to the
    // first word of a freed object, or a short overrun off the object before
    // it, misses the pointer the next allocation follows.
    m_next_offset = ustl::round_down(m_user_size / 2, WORD_SIZE);

    phys_size = ustl::round_up(phys_size, align);

    auto const order = calculate_order(static_cast<u32>(phys_size));
    if (static_cast<i32>(order) < 0) {
        return Status::InternalError;
    }

    m_phys_size = static_cast<u32>(phys_size);
    m_order = static_cast<u16>(order);
    m_num_objects = static_cast<u16>(calculate_order_objects(order, m_phys_size));
    m_min_order = static_cast<u16>(order_for_bytes(m_phys_size));
    m_min_num_objects = static_cast<u16>(calculate_order_objects(m_min_order, m_phys_size));
    return Status::Ok;
}

auto MemCache::init_cache() -> Status {
    if (auto const status = compute_layout(); Status::Ok != status) {
        return status;
    }

    m_min_partial =
        std::clamp(ustl::bit_ceil(m_phys_size) / 2, MIN_PARTIAL_SLABS, MAX_PARTIAL_SLABS);

    // CpuCache first, and the order matters. NodeCache::on_mem_cache_init()
    // allocates its NodeCaches out of NODE_CACHE -- and when the cache being
    // brought up *is* NODE_CACHE, that is a call into this very object's
    // allocate(), which reads m_cpu_caches. Setting the cpu caches up first is
    // what lets the node cache carve its own NodeCaches out of a fresh slab
    // instead of chasing an uninitialised member.
    //
    // CpuCache has no matching dependency: CpuLocal keeps its own arena
    // precisely so that the slab can be built on top of it.
    if (auto const status = CpuCache::on_mem_cache_init(*this); Status::Ok != status) {
        return status;
    }

    if (auto const status = NodeCache::on_mem_cache_init(*this); Status::Ok != status) {
        return status;
    }

    {
        Guard guard{CACHE_LOCK};
        GLOBAL_CACHES.push_back(*this);
    }
    return Status::Ok;
}

auto MemCache::alias(char const *name, usize size, usize align, Options, ustl::Arc<Self> *)
    -> Status {
    // TODO(SmallHuaZi): unimplemented -- nothing creates an aliasing cache yet.
    return Status::Unimplemented;
}

auto MemCache::create(char const *name, usize size, usize align, Options options,
                      ustl::Arc<Self> *out) -> Status {
    auto *const raw_self = SELF_CACHE->allocate(ALLOC_KERNEL);
    if (!raw_self) {
        return Status::NoMemory;
    }

    auto *const self = new (raw_self) Self(name, size, align, options);
    auto cleanup = gktl::defer([self]() {
        self->~Self();
        SELF_CACHE->free(self);
    });

    if (auto const status = self->init_cache(); Status::Ok != status) {
        return status;
    }

    *out = ustl::Arc<Self>::adopt(self);
    cleanup.cancel();
    return Status::Ok;
}

auto MemCache::create_boot(Self &self, char const *name, usize size, usize align, Options options)
    -> Status {
    // |self| is raw storage. The bootstrap and kmalloc caches live in LazyInit
    // slots that are initialized in place without calling SELF_CACHE.
    auto *const cache = new (&self) Self(name, size, align, options);
    return cache->init_cache();
}

auto MemCache::allocate_local(Gaf alloc_flags, NodeId nid, CpuCache &cc) -> void * {
    // 1. Fast path: active slab for this CPU's local node, guarded end-to-end
    //    by CpuCache::m_lock (IrqSave) -> NodeCache::m_lock.
    if (auto *const object = cc.allocate_from_active()) {
        return object;
    }

    auto *const node_cache = m_node_caches[nid];
    if (!node_cache) [[unlikely]] {
        return nullptr;
    }

    // 2. Slow path: take a partial slab (and its first object) from this node,
    //    or allocate a fresh slab from the buddy allocator outside LocalLock.
    Slab *slab = nullptr;
    auto *object = node_cache->take_partial_object(&slab);
    if (!object) {
        slab = SlabHandle::create(*this, *node_cache, m_alloc_flags | alloc_flags, m_order,
                                  m_phys_size, m_next_offset, nid);
        if (!slab) {
            return nullptr;
        }
        // Private to this thread until published below; no lock needed yet.
        object = SlabHandle::pop_object(slab);
        DEBUG_ASSERT(object, "a freshly created slab had no free objects");
        if (!SlabHandle::has_object(slab)) {
            SlabHandle::set_state(slab, page::SlabState::Full);
            return object;
        }
    }

    // Install into this CPU's active slot when the slab can serve more objects.
    // If an IRQ installed another slab while we were outside LocalLock, park
    // the displaced slab back onto its own NodeCache.
    if (slab) {
        if (auto *const displaced = cc.install_active(slab)) {
            if (auto *const to_destroy =
                    SlabHandle::node_cache(displaced)->park_active(displaced, m_min_partial)) {
                SlabHandle::destroy(to_destroy);
            }
        }
    }

    return object;
}

auto MemCache::allocate_remote(Gaf alloc_flags, NodeId nid) -> void * {
    auto *const node_cache = m_node_caches[nid];
    if (!node_cache) [[unlikely]] {
        return nullptr;
    }

    if (auto *const object = node_cache->take_object_direct()) {
        return object;
    }

    auto *const slab = SlabHandle::create(*this, *node_cache, m_alloc_flags | alloc_flags, m_order,
                                          m_phys_size, m_next_offset, nid);
    if (!slab) {
        return nullptr;
    }

    auto *const object = SlabHandle::pop_object(slab);
    DEBUG_ASSERT(object, "a freshly created slab had no free objects");
    if (!SlabHandle::has_object(slab)) {
        SlabHandle::set_state(slab, page::SlabState::Full);
        return object;
    }

    // Remote slabs are never installed into the local CPU's active slot.
    if (auto *const to_destroy = node_cache->park_active(slab, m_min_partial)) {
        SlabHandle::destroy(to_destroy);
    }
    return object;
}

auto MemCache::allocate(Gaf alloc_flags, NodeId nid) -> void * {
    task::AutoPreemptDisabler preempt_disabler{};

    auto const local_nid = current_node();
    if (nid >= MAX_NODES) {
        nid = local_nid;
    }
    DEBUG_ASSERT(nid < MAX_NODES, "current_node() returned an unusable node");

    if (nid != local_nid) {
        return allocate_remote(alloc_flags, nid);
    }
    return allocate_local(alloc_flags, nid, *m_cpu_caches.ptr_mut());
}

auto MemCache::free(void *object) -> void {
    if (!object) {
        return;
    }

    // The object pointer may be anywhere inside the slab, so resolve it to the
    // head descriptor, which is where the metadata lives.
    auto *const host = virt_to_folio(object);
    DEBUG_ASSERT(host, "freeing an address that is outside the physmap");
    DEBUG_ASSERT(host->try_as<page::SlabBody>(), "freeing an address that no slab backs");
    DEBUG_ASSERT(SlabHandle::owner(host) == this,
                 "object returned to a cache that does not own it");

    auto *const node_cache = SlabHandle::node_cache(host);
    DEBUG_ASSERT(node_cache, "slab without an owning node cache");

    if (auto *const to_destroy = node_cache->return_object(host, object, m_min_partial)) {
        // Outside the node lock on purpose: this walks into the buddy
        // allocator, which takes locks of its own.
        SlabHandle::destroy(to_destroy);
    }
}

} // namespace ours::mm
