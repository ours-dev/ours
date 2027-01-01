/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef HEAP_NEW_HPP
#define HEAP_NEW_HPP 1

#include <heap/kmalloc.hpp>

#include <new>

// The kernel's `new` and `delete`: heap::allocate_raw() and heap::deallocate_raw(), spelled the way
// the language wants them. A buffer too large for them is heap::vmalloc()'s, by that name.
//
// Every allocation function here is noexcept, and that is load-bearing: without it the language
// lets the compiler assume it never returns null, so `new (alloc_flags) T(...)` would run T's
// constructor on address zero and the caller's `if (!p)` would never be reached.

/// Storage from heap::allocate_raw() for a new-expression.
///
/// Behavior: physically contiguous at every size, and no sleeping lock on the way, so it may be
///   used with a spin lock held or from an interrupt handler, with ALLOC_ATOMIC.
///
/// Returns:
/// - the storage
/// - null when there is none, or for more than heap::KMALLOC_MAX_SIZE; the new-expression is then
///   null too, and nothing was constructed
[[nodiscard]]
auto operator new(usize size, ours::mm::Gaf alloc_flags) noexcept -> void *;

[[nodiscard]]
auto operator new[](usize size, ours::mm::Gaf alloc_flags) noexcept -> void *;

/// The node-affine forms: |nid| is where the search for memory starts, as for mm::alloc_frames().
[[nodiscard]]
auto operator new(usize size, ours::mm::Gaf alloc_flags, ours::NodeId nid) noexcept -> void *;

[[nodiscard]]
auto operator new[](usize size, ours::mm::Gaf alloc_flags, ours::NodeId nid) noexcept -> void *;

/// The forms the compiler picks for a type aligned to more than __STDCPP_DEFAULT_NEW_ALIGNMENT__.
///
/// Behavior: without them it would drop the alignment and use the ones above, without a word.
[[nodiscard]]
auto operator new(usize size, std::align_val_t align, ours::mm::Gaf alloc_flags) noexcept -> void *;

[[nodiscard]]
auto operator new[](usize size, std::align_val_t align, ours::mm::Gaf alloc_flags) noexcept
    -> void *;

[[nodiscard]]
auto operator new(usize size, std::align_val_t align, ours::mm::Gaf alloc_flags,
                  ours::NodeId nid) noexcept -> void *;

[[nodiscard]]
auto operator new[](usize size, std::align_val_t align, ours::mm::Gaf alloc_flags,
                    ours::NodeId nid) noexcept -> void *;

// Every overload of `delete` the compiler can emit is declared. A missing one is not a link error,
// since //kernel/lib/libc carries weak no-op stubs for those libc++ references, but a silent leak.

/// Gives back what any `new` above returned, whichever overload the compiler picked: the block the
/// pointer leads to knows what was allocated.
auto operator delete(void *ptr) noexcept -> void;

auto operator delete[](void *ptr) noexcept -> void;

auto operator delete(void *ptr, usize size) noexcept -> void;

auto operator delete[](void *ptr, usize size) noexcept -> void;

auto operator delete(void *ptr, std::align_val_t align) noexcept -> void;

auto operator delete[](void *ptr, std::align_val_t align) noexcept -> void;

auto operator delete(void *ptr, usize size, std::align_val_t align) noexcept -> void;

auto operator delete[](void *ptr, usize size, std::align_val_t align) noexcept -> void;

#endif // #ifndef HEAP_NEW_HPP
