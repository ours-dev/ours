/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <heap/kmalloc.hpp>

#include <algorithm>
#include <array>

#include <ours/assert.hpp>
#include <ours/mm/object_cache.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/mm/priv/alloc_failure.hpp>
#include <ours/platform/init.hpp>
#include <ustl/bit.hpp>
#include <ustl/lazy_init.hpp>

using ours::MAX_NODES;
using ours::Status;
using ours::mm::MemCache;

using namespace ours::mm;

namespace heap {
/// Names outlive the caches on purpose: MemCache stores the pointer it is
/// given and never copies the string, so anything with automatic storage
/// would dangle as soon as init_kmalloc() returned.
constexpr static char const *MALLOC_CACHE_NAMES[KMALLOC_NUM_CACHES] = {
    "kmalloc-8",   "kmalloc-16",  "kmalloc-32",   "kmalloc-64",   "kmalloc-128",
    "kmalloc-256", "kmalloc-512", "kmalloc-1024", "kmalloc-2048", "kmalloc-4096",
};

static auto get_allocation_index(usize size) -> usize {
    DEBUG_ASSERT(size <= KMALLOC_MAX_CACHE_SIZE, "size has no kmalloc size class");

    if (size <= KMALLOC_MIN_SIZE) {
        return 0;
    }

    // Round up to the next power of two and index by its log. Clamped rather
    // than subtracted blindly: for a size below the smallest class the width
    // is under KMALLOC_MIN_ORDER and the difference would wrap.
    auto const width = ustl::bit_width<usize>(size - 1);
    return width - KMALLOC_MIN_ORDER;
}

// Size-class caches are typeless by nature -- they serve raw byte sizes, not
// one particular type -- so they use MemCache directly rather than
// ObjectCache. LazyInit gives static storage without running MemCache's
// private constructor; create_boot() initializes in place, the same pattern
// MemCache::init() uses for its own bootstrap caches.
static std::array<ustl::LazyInit<MemCache>, KMALLOC_NUM_CACHES> KMALLOC_CACHE;

/// A block of whole pages for a request no size class holds. Its head frame says so (Role::Heap)
/// and records its order, which is all kfree() needs.
static auto allocate_block(usize const size, Gaf const alloc_flags, NodeId const nid) -> void * {
    auto const pages = ustl::round_up(size, usize{PAGE_SIZE}) / PAGE_SIZE;
    auto const frame = alloc_frames(alloc_flags, get_order(pages), nid);
    if (!frame) {
        return nullptr;
    }
    (*frame)->become<page::HeapBody>();
    return PhysMap::phys_to_virt<void>(frame_to_phys(*frame));
}

auto kmalloc(usize const size, Gaf const alloc_flags, NodeId const nid) -> void * {
    if (size > KMALLOC_MAX_CACHE_SIZE) [[unlikely]] {
        return size > KMALLOC_MAX_SIZE ? nullptr : allocate_block(size, alloc_flags, nid);
    }

    // |nid| as it came: MAX_NODES is what lets the cache answer from this CPU's own objects.
    return KMALLOC_CACHE[get_allocation_index(size)]->allocate(alloc_flags, nid);
}

auto kfree(void *const object) -> void {
    if (!object) {
        return;
    }

    // A bare pointer of unknown provenance, so what its block is used for is asked, not assumed.
    auto *const head = virt_to_folio(object);
    DEBUG_ASSERT(head, "kfree() on an address that is outside the physmap");
    if (auto const *const slab = head->try_as<page::SlabBody>()) [[likely]]
    {
        auto *const cache = static_cast<MemCache *>(slab->owner);
        DEBUG_ASSERT(cache, "slab has no owning cache");
        cache->free(object);
        return;
    }

    DEBUG_ASSERT(head->is_role(page::Role::Heap),
                 "kfree() on an address the heap did not give out");
    DEBUG_ASSERT(PhysMap::phys_to_virt<void>(frame_to_phys(head)) == object,
                 "kfree() on an address inside a block");
    free_frames(head);
}

auto allocate_raw(usize const bytes, usize const align, Gaf const alloc_flags, NodeId const nid)
    -> void * {
    DEBUG_ASSERT(ustl::has_single_bit(align), "alignment {} is not a power of two", align);
#if MM_TEST_ALLOC_FAILURE
    if (test::AllocationFailure::hit(test::AllocationSite::Heap)) {
        return nullptr;
    }
#endif
    // Every size is served at a multiple of itself, rounded up to a power of two: an object of a
    // size class by its place in the slab, a block by the buddy.
    return kmalloc(std::max(bytes, align), alloc_flags, nid);
}

auto deallocate_raw(void *const storage) -> void {
    kfree(storage);
}

INIT_CODE
auto init_kmalloc() -> void {
    for (usize i = 0; i < KMALLOC_CACHE.size(); ++i) {
        // data(), not init(): create_boot() initializes the cache in place,
        // exactly as MemCache::init() does for its own bootstrap caches.
        // Calling init() would need a default constructor MemCache does not
        // have -- its constructors are private and take the layout up front.
        auto const size = usize{1} << (i + KMALLOC_MIN_ORDER);
        auto const status = MemCache::create_boot(*KMALLOC_CACHE[i].data(), MALLOC_CACHE_NAMES[i],
                                                  size, size, MemCache::Options::CacheAlign);
        ASSERT(Status::Ok == status, "no memory for a kmalloc size class");
    }
}

} // namespace heap
