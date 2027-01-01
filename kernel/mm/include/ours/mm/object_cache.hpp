/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_OBJECT_CACHE_HPP
#define OURS_MM_OBJECT_CACHE_HPP 1

#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/cfg.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/priv/alloc_failure.hpp>
#include <ours/sync/mutex.hpp>

#include <array>

#include <gktl/canary.hpp>
#include <lockdep/lock_class.hpp>
#include <logz4/log.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/mem/object.hpp>
#include <ustl/rc.hpp>

namespace ours::mm {

class MemCache final: public ustl::RefCounted<MemCache, ustl::sync::ThreadSafePolicy> {
    using Self = MemCache;

  public:
    /// Only what some caller passes. Dma and Dma32, Merge, Reclaim and Alias
    /// went because none did: there are no DMA zones to ask for, nothing
    /// merges caches (and merging, if it comes, is a default to opt out of,
    /// not a flag to opt in to), and Reclaim mapped to a Gaf that would have
    /// made slab refills block, where all it should say is how to group
    /// reclaimable objects.
    /// RedZone and Poison went with the layout they reserved room in: nothing
    /// ever wrote the guard bytes or checked them.
    enum class Options : u32 {
        /// No special layout or backing policy.
        None = 0,

        /// Align objects to cache-line boundaries (or a cache-line divisor for
        /// sub-line sizes so objects never straddle a cache line).
        CacheAlign = 4_bit,

        /// Back this cache's slabs with folios (compound pages).
        ///
        /// TODO(SmallHuaZi): SlabHandle::create() ignores this bit today and
        /// allocates as before; wire folio backing there. Call sites already
        /// pass the flag so the option is part of the public shape.
        Folio = 13_bit,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(Options);

    /// Storage reclaim for MemCache instances: returns the storage to the
    /// self-cache (`SELF_CACHE->free`) after `~MemCache()` runs.
    struct Disposer {
        auto operator()(MemCache *pointer) const noexcept -> void;
    };

    static auto init() -> Status;

    static auto create(char const *name, usize size, usize align, Options, ustl::Arc<Self> *)
        -> Status;

    static auto create_boot(Self &self, char const *name, usize size, usize align, Options)
        -> Status;

    /// One object of this cache, zeroed if |alloc_flags| says Gaf::Zero.
    ///
    /// Behavior: |nid| names the node it has to come from, under that node's
    /// lock. MAX_NODES names none, and is what lets this CPU's own objects serve
    /// it without a lock: a caller with no preference must not resolve the
    /// node itself.
    [[nodiscard]]
    auto allocate(Gaf alloc_flags, NodeId nid = MAX_NODES) -> void *;

    auto free(void *) -> void;

    auto alias(char const *name, usize size, usize align, Options, ustl::Arc<Self> *) -> Status;

    [[nodiscard]]
    FORCE_INLINE
    auto name() const -> char const * {
        return m_name;
    }

  private:
    class CpuCache;
    class NodeCache;
    class SlabHandle;

    friend class ustl::RefCounted<MemCache, ustl::sync::ThreadSafePolicy>;

    MemCache(char const *name, usize size, usize align, Options);
    ~MemCache();

    auto init_cache() -> Status;

    auto compute_layout() -> Status;

    /// allocate() without the zeroing.
    [[nodiscard]]
    auto take_object(Gaf alloc_flags, NodeId nid) -> void *;

    auto allocate_local(Gaf alloc_flags, NodeId nid, CpuCache &cc) -> void *;

    auto allocate_remote(Gaf alloc_flags, NodeId nid) -> void *;

    gktl::Canary m_canary;
    char const *m_name;
    Options m_options;

    /// The size in bytes occupied by an object including alignment padding.
    u32 m_phys_size;
    /// The requested size in bytes of the user object.
    u32 m_user_size;
    /// Byte offset inside a free object where the next-object pointer lives.
    u32 m_next_offset;
    /// Effective alignment of each object.
    u32 m_user_align;

    u32 m_min_partial;

    u16 m_num_objects;
    u16 m_order;

    u16 m_min_num_objects;
    u16 m_min_order;

    Gaf m_alloc_flags;

    CpuLocal::PerCpu<CpuCache> m_cpu_caches;
    std::array<NodeCache *, MAX_NODES> m_node_caches;

    ustl::collections::intrusive::ListMemberHook<> m_managed_hook;
    USTL_DECLARE_LIST_MEMBER(Self, List, m_managed_hook);

    static lockdep::Lock<sync::Mutex> CACHE_LOCK;
    static List GLOBAL_CACHES TA_GUARDED(CACHE_LOCK);

    /// Not guarded by CACHE_LOCK, deliberately. init() fills it in, once,
    /// before the first cache exists, and nothing writes it afterwards; the
    /// allocation path reads it on every slab refill. Putting a sleeping
    /// Mutex on that read would be wrong twice over -- the hot path cannot
    /// take it, and a lock protects against writers, of which there are none
    /// after bring-up.
    static NodeMask SLAB_NODES;
};

/// Typed slab cache for one object type |T|.
///
/// MemCache is typeless: it hands out raw byte chunks for general allocators
/// such as kmalloc. ObjectCache<T> layers type knowledge on top of a MemCache
/// -- sizing and aligning by sizeof(T)/alignof(T), and pairing allocation with
/// in-place construction and destruction.
template <typename T>
class ObjectCache final {
    using Self = ObjectCache;

  public:
    constexpr ObjectCache() = default;
    ~ObjectCache() = default;

    ObjectCache(Self const &) = delete;
    auto operator=(Self const &) -> Self & = delete;
    ObjectCache(Self &&) = delete;
    auto operator=(Self &&) -> Self & = delete;

    [[nodiscard]]
    auto init(char const *name, MemCache::Options options = MemCache::Options::None) -> Status {
        return MemCache::create(name, sizeof(T), alignof(T), options, &m_cache);
    }

    [[nodiscard]]
    auto is_ready() const -> bool {
        return bool(m_cache);
    }

    /// Hands back uninitialized storage for one |T|, for two-phase callers
    /// that construct it themselves later. Prefer get() otherwise.
    [[nodiscard]]
    auto allocate(Gaf alloc_flags, NodeId nid = MAX_NODES) -> T * {
        DEBUG_ASSERT(m_cache, "ObjectCache for this type is not initialized");
#if MM_TEST_ALLOC_FAILURE
        if (test::AllocationFailure::hit(test::AllocationSite::Object)) {
            return nullptr;
        }
#endif
        return static_cast<T *>(m_cache->allocate(alloc_flags, nid));
    }

    /// Releases storage from allocate() without running |T|'s destructor.
    auto deallocate(T *storage) -> void {
        if (storage) {
            m_cache->free(storage);
        }
    }

    template <typename... Args>
    [[nodiscard]]
    auto get(Gaf alloc_flags, Args &&...args) -> T * {
        auto *const storage = allocate(alloc_flags);
        if (!storage) {
            return nullptr;
        }
        return new (storage) T(ustl::forward<Args>(args)...);
    }

    /// Like get(), but requests storage from NUMA node |nid|. Named separately
    /// from get() so an integer first constructor argument cannot silently
    /// select a NUMA node.
    template <typename... Args>
    [[nodiscard]]
    auto get_on_node(Gaf alloc_flags, NodeId nid, Args &&...args) -> T * {
        auto *const storage = allocate(alloc_flags, nid);
        if (!storage) {
            return nullptr;
        }
        return new (storage) T(ustl::forward<Args>(args)...);
    }

    auto put(T *object) -> void {
        if (object) {
            object->~T();
            m_cache->free(object);
        }
    }

  private:
    ustl::Arc<MemCache> m_cache;
};

} // namespace ours::mm

#endif // #ifndef OURS_MM_OBJECT_CACHE_HPP
