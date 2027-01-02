/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef HEAP_VMALLOC_HPP
#define HEAP_VMALLOC_HPP 1

#include <span>

#include <cstddef>

#include <ours/mm/alloc_flags.hpp>
#include <ours/types.hpp>
#include <ustl/option.hpp>
#include <ustl/rc.hpp>

namespace ours::mm {
class VmArea;
} // namespace ours::mm

namespace heap {
using ours::mm::Gaf;

/// A buffer contiguous in the kernel's address space only, its pages wherever the page allocator
/// had them. For memory too large for `new`, which is contiguous in physical memory too.
///
/// The page after the last one is never mapped, so running off the end is a fault at once. The
/// memory goes back with the object, which takes sleeping locks, as vmalloc() does.
class VmBuffer final {
    using Self = VmBuffer;

  public:
    VmBuffer(VmBuffer &&other) noexcept;
    auto operator=(VmBuffer &&other) noexcept -> VmBuffer &;
    VmBuffer(VmBuffer const &) = delete;
    auto operator=(VmBuffer const &) -> VmBuffer & = delete;
    ~VmBuffer();

    /// The bytes asked for, the first of them at the start of a page.
    [[nodiscard]]
    auto bytes() const [[clang::lifetimebound]] -> std::span<std::byte> {
        return m_bytes;
    }

  private:
    friend auto vmalloc(usize size, Gaf alloc_flags) -> ustl::Option<VmBuffer>;

    VmBuffer(ustl::Arc<ours::mm::VmArea> area, std::span<std::byte> bytes);

    auto reset() -> void;

    /// The buffer's pages and the unmapped one after them. Null once moved from.
    ustl::Arc<ours::mm::VmArea> m_area;
    std::span<std::byte> m_bytes;
};

/// Reserves the address window the buffers are placed in.
///
/// Pre:
/// - it is called once, at boot, when the kernel's address space exists
auto init_vmalloc() -> void;

/// |size| bytes contiguous in the kernel's address space.
///
/// Behavior: every page is there when it returns, so no access faults. Zeroed only if |alloc_flags|
///   carries Gaf::Zero.
///
/// Returns:
/// - the buffer
/// - none when there is no memory or no room in the window, for a |size| of 0, and before
///   init_vmalloc()
///
/// Pre:
/// - the caller may sleep, and |alloc_flags| says so with Gaf::CanBlock
[[nodiscard]]
auto vmalloc(usize size, Gaf alloc_flags) -> ustl::Option<VmBuffer>;

} // namespace heap

#endif // #ifndef HEAP_VMALLOC_HPP
