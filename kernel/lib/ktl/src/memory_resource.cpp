/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ktl/memory_resource.hpp>

#include <heap/kmalloc.hpp>
#include <ours/mm/priv/alloc_failure.hpp>

namespace ktl {

auto KernelMemoryResource::do_try_allocate(std::size_t const bytes,
                                           std::size_t const alignment) noexcept
    -> ustl::Result<void *, ustl::collections::Error> {
#if MM_TEST_ALLOC_FAILURE
    using ours::mm::test::AllocationFailure;
    using ours::mm::test::AllocationSite;
    if (AllocationFailure::hit(AllocationSite::Collection)) {
        return ustl::err(ustl::collections::Error::OutOfMemory);
    }
#endif

    auto *const pointer = heap::allocate_raw(bytes, alignment, m_alloc_flags);
    if (pointer == nullptr) {
        return ustl::err(ustl::collections::Error::OutOfMemory);
    }
    return ustl::ok(pointer);
}

auto KernelMemoryResource::do_deallocate(void *const pointer, std::size_t, std::size_t) noexcept
    -> void {
    heap::deallocate_raw(pointer);
}

auto kernel_memory_resource() noexcept -> KernelMemoryResource & {
    static KernelMemoryResource RESOURCE{ours::mm::ALLOC_KERNEL};
    return RESOURCE;
}

auto init_memory_resource() -> void {
    auto _ = ustl::collections::set_default_resource(&kernel_memory_resource());
}

} // namespace ktl
