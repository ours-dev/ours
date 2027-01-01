/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef HEAP_KMALLOC_HPP
#define HEAP_KMALLOC_HPP 1

#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/cfg.hpp>
#include <ours/node_mask.hpp>
#include <ours/types.hpp>

namespace heap {
/// Spelled through ours::mm rather than through ktl's aliases for the same types: ktl depends on
/// //kernel/mm:headers, and this library depends on mm too, so taking the alias would put ktl on
/// the path between them. The types are identical either way (ktl::Gaf *is* ours::mm::Gaf).
using ours::NodeId;
using ours::mm::Gaf;

/// The size-class ladder. Cache |i| serves objects of 2^(i + KMALLOC_MIN_ORDER) bytes, so deriving
/// the bound from the last cache rather than writing 4096 keeps an off-by-one from indexing past
/// the end of the cache array.
inline constexpr auto KMALLOC_NUM_CACHES = usize{10};
inline constexpr auto KMALLOC_MIN_ORDER = usize{3};
inline constexpr auto KMALLOC_MIN_SIZE = usize{1} << KMALLOC_MIN_ORDER;

/// The largest request a size class serves. Above it a request takes a whole block of the page
/// allocator, rounded up to a power of two pages.
inline constexpr auto KMALLOC_MAX_CACHE_SIZE = usize{1}
                                               << (KMALLOC_NUM_CACHES - 1 + KMALLOC_MIN_ORDER);

/// The largest request the heap serves at all: one block of the page allocator's highest order.
inline constexpr auto KMALLOC_MAX_SIZE = usize{PAGE_SIZE} << MAX_FRAME_ORDER;

auto init_kmalloc() -> void;

/// |size| bytes that are contiguous in physical memory, through the physmap.
///
/// Behavior: takes no sleeping lock at any size, so a caller that cannot block passes ALLOC_ATOMIC
///   and may hold a spin lock. |nid| is the node to take the memory from. MAX_NODES names none: up
///   to KMALLOC_MAX_CACHE_SIZE the calling CPU's cache then serves it, and above that the page
///   allocator walks the nodes as the thread's placement policy says.
///
/// Returns:
/// - memory aligned to |size| rounded up to a power of two
/// - null when there is none, and for a size above KMALLOC_MAX_SIZE
[[nodiscard]]
auto kmalloc(usize size, Gaf alloc_flags, NodeId nid = ours::MAX_NODES) -> void *;

/// Gives back what kmalloc() returned; null is ignored.
///
/// Behavior: takes no sleeping lock either.
auto kfree(void *object) -> void;

/// Uninitialized storage of |bytes| bytes at a multiple of |align|: what a container builds its
/// elements in, and what every `new` of the kernel takes.
///
/// Behavior: as kmalloc(), for the larger of |bytes| and |align|.
///
/// Returns:
/// - the storage
/// - null when there is none, and when |bytes| or |align| is above KMALLOC_MAX_SIZE
///
/// Pre:
/// - |align| is a power of two
[[nodiscard]]
auto allocate_raw(usize bytes, usize align, Gaf alloc_flags, NodeId nid = ours::MAX_NODES)
    -> void *;

/// Gives back what allocate_raw() returned; null is ignored.
auto deallocate_raw(void *storage) -> void;

} // namespace heap

#endif // #ifndef HEAP_KMALLOC_HPP
