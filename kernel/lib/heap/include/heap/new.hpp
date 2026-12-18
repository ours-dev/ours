/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef HEAP_NEW_HPP
#define HEAP_NEW_HPP 1

#include <heap/kmalloc.hpp>

#include <new>

/// The kernel's `new`, and the one place the choice between the two allocators is made.
///
/// `new (alloc_flags) T` serves any size: at or below heap::KMALLOC_MAX_SIZE from a kmalloc size
/// class, above it from vmalloc's window. Callers do not choose: where the boundary sits is a
/// property of the size-class ladder, not of the object being allocated.
///
/// `noexcept` is load-bearing: without it the language lets the compiler assume the allocation
/// function never returns null, so `new (alloc_flags) T(...)` would run T's constructor on address
/// zero and the caller's `if (!p)` would never be reached. With it, a new-expression whose
/// allocation returns null evaluates to null without constructing anything.
///
/// Alignment: kmalloc answers alignof(usize), vmalloc answers a whole page. There is no
/// `std::align_val_t` overload, so an over-aligned type allocated through these forms is
/// under-aligned on the kmalloc side (docs/repairs/260908/heap.md).
///
/// Above the threshold these inherit vmalloc's calling contract: they may block, so they must not
/// be used from an interrupt handler or with a spin lock held.
[[nodiscard]]
auto operator new(usize size, ours::mm::Gaf alloc_flags) noexcept -> void *;

[[nodiscard]]
auto operator new[](usize size, ours::mm::Gaf alloc_flags) noexcept -> void *;

/// The node-affine forms. Only kmalloc honours the node hint; a request large
/// enough to reach vmalloc is served from wherever the buddy allocator has
/// room, because a virtually contiguous range is stitched from scattered
/// frames and pinning all of them to one node would be a much stronger
/// promise than the caller asked for.
[[nodiscard]]
auto operator new(usize size, ours::mm::Gaf alloc_flags, ours::NodeId nid) noexcept -> void *;

[[nodiscard]]
auto operator new[](usize size, ours::mm::Gaf alloc_flags, ours::NodeId nid) noexcept -> void *;

/// Deallocation routes on the address, not the size. The two allocators return addresses from
/// disjoint regions (kmalloc's out of the physmap, vmalloc's out of its own window), so a range
/// test answers the question in two instructions; there is no header on either allocation, and the
/// size, where the compiler supplies one at all, describes the object rather than the allocation.
///
/// Every overload the compiler can emit is defined here, including the sized and array forms, all
/// forwarding to the same routing function: a missing one does not produce a link error
/// (//kernel/lib/libc carries weak no-op stubs for the ones libc++ references) but a silent leak.
///
/// The deallocation functions carry noexcept because the standard gives them that specification;
/// libc++'s <new> insists on it when a kernel header lands in a hosted build (the unit tests).
auto operator delete(void *ptr) noexcept -> void;

auto operator delete[](void *ptr) noexcept -> void;

auto operator delete(void *ptr, usize size) noexcept -> void;

auto operator delete[](void *ptr, usize size) noexcept -> void;

#endif // #ifndef HEAP_NEW_HPP
