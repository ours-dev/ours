/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <heap/new.hpp>

#include <cstddef>

namespace {
/// What kmalloc() promises for any size, and so what a `new` without an alignment gets.
constexpr auto DEFAULT_ALIGNMENT = heap::KMALLOC_MIN_SIZE;
static_assert(__STDCPP_DEFAULT_NEW_ALIGNMENT__ <= DEFAULT_ALIGNMENT,
              "the compiler leaves out the alignment of a type the heap would under-align");
} // namespace

/// The property the whole nullptr-on-failure convention rests on. [expr.new] lets a new-expression
/// skip the constructor and evaluate to null only when the allocation function it selected has a
/// non-throwing exception specification; without the noexcept every `if (!p)` in the kernel becomes
/// unreachable behind a constructor that already ran on address zero. It cannot be observed from
/// the boot self-check without arranging an allocation failure for a type with a constructor, so it
/// is pinned here.
static_assert(noexcept(::operator new(usize{}, ours::mm::Gaf{})),
              "the kernel's placement new must be non-throwing");
static_assert(noexcept(::operator new[](usize{}, ours::mm::Gaf{})),
              "the kernel's placement new[] must be non-throwing");
static_assert(noexcept(::operator new(usize{}, std::align_val_t{}, ours::mm::Gaf{})),
              "the kernel's aligned placement new must be non-throwing");
static_assert(noexcept(::operator new[](usize{}, std::align_val_t{}, ours::mm::Gaf{})),
              "the kernel's aligned placement new[] must be non-throwing");

auto operator new(usize const size, ours::mm::Gaf const alloc_flags) noexcept -> void * {
    return heap::allocate_raw(size, DEFAULT_ALIGNMENT, alloc_flags);
}

auto operator new[](usize const size, ours::mm::Gaf const alloc_flags) noexcept -> void * {
    return heap::allocate_raw(size, DEFAULT_ALIGNMENT, alloc_flags);
}

auto operator new(usize const size, ours::mm::Gaf const alloc_flags,
                  ours::NodeId const nid) noexcept -> void * {
    return heap::allocate_raw(size, DEFAULT_ALIGNMENT, alloc_flags, nid);
}

auto operator new[](usize const size, ours::mm::Gaf const alloc_flags,
                    ours::NodeId const nid) noexcept -> void * {
    return heap::allocate_raw(size, DEFAULT_ALIGNMENT, alloc_flags, nid);
}

auto operator new(usize const size, std::align_val_t const align,
                  ours::mm::Gaf const alloc_flags) noexcept -> void * {
    return heap::allocate_raw(size, static_cast<usize>(align), alloc_flags);
}

auto operator new[](usize const size, std::align_val_t const align,
                    ours::mm::Gaf const alloc_flags) noexcept -> void * {
    return heap::allocate_raw(size, static_cast<usize>(align), alloc_flags);
}

auto operator new(usize const size, std::align_val_t const align, ours::mm::Gaf const alloc_flags,
                  ours::NodeId const nid) noexcept -> void * {
    return heap::allocate_raw(size, static_cast<usize>(align), alloc_flags, nid);
}

auto operator new[](usize const size, std::align_val_t const align, ours::mm::Gaf const alloc_flags,
                    ours::NodeId const nid) noexcept -> void * {
    return heap::allocate_raw(size, static_cast<usize>(align), alloc_flags, nid);
}

auto operator delete(void *const ptr) noexcept -> void {
    heap::deallocate_raw(ptr);
}

auto operator delete[](void *const ptr) noexcept -> void {
    heap::deallocate_raw(ptr);
}

/// The sized and aligned forms, which exist because the compiler emits calls to them: clang
/// predefines __cpp_sized_deallocation at -std=c++2c, so every deleting destructor in the image
/// references operator delete(void*, size_t). Size and alignment are ignored: they describe the
/// object, and the block the pointer leads to records what was allocated.
auto operator delete(void *const ptr, usize) noexcept -> void {
    heap::deallocate_raw(ptr);
}

auto operator delete[](void *const ptr, usize) noexcept -> void {
    heap::deallocate_raw(ptr);
}

auto operator delete(void *const ptr, std::align_val_t) noexcept -> void {
    heap::deallocate_raw(ptr);
}

auto operator delete[](void *const ptr, std::align_val_t) noexcept -> void {
    heap::deallocate_raw(ptr);
}

auto operator delete(void *const ptr, usize, std::align_val_t) noexcept -> void {
    heap::deallocate_raw(ptr);
}

auto operator delete[](void *const ptr, usize, std::align_val_t) noexcept -> void {
    heap::deallocate_raw(ptr);
}
