/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KTL_ALLOCATOR_HPP
#define KTL_ALLOCATOR_HPP 1

#include <heap/kmalloc.hpp>
#include <ustl/collections/allocator.hpp>

namespace ktl {
/// The kernel heap as the allocator of a container: raw storage from heap::allocate_raw(). It holds
/// nothing, and takes the allocation flags as its hint, ALLOC_KERNEL when a call names none.
///
/// ustl::collections::Allocator is the one to take where the heap is chosen at run time.
template <typename T>
class [[nodiscard]] Allocator final {
  public:
    using Value = T;
    template <typename U>
    using Rebind = Allocator<U>;

    /// Uninitialized storage for |count| objects, aligned for them.
    ///
    /// Returns:
    /// - the storage
    /// - CapacityOverflow when the size does not fit a usize
    /// - OutOfMemory when heap::allocate_raw() has none
    [[nodiscard]]
    static auto try_allocate(usize const count,
                             ours::mm::Gaf const alloc_flags = ours::mm::ALLOC_KERNEL) noexcept
        -> ustl::Result<T *, ustl::collections::Error> {
        if (count > ustl::collections::detail::max_allocation_count<T>()) {
            return ustl::err(ustl::collections::Error::CapacityOverflow);
        }
        auto *const storage = heap::allocate_raw(count * sizeof(T), alignof(T), alloc_flags);
        if (storage == nullptr) {
            return ustl::err(ustl::collections::Error::OutOfMemory);
        }
        return ustl::ok(static_cast<T *>(storage));
    }

    /// Gives storage back that holds no object any more; null is ignored.
    static auto deallocate(T *const storage, usize) noexcept -> void {
        heap::deallocate_raw(storage);
    }
};

} // namespace ktl

#endif // #ifndef KTL_ALLOCATOR_HPP
