/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_MAPPED_BUFFER_HPP
#define APP_MAPPED_BUFFER_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>

#include <ustl/result.hpp>

namespace app {
/// Zeroed memory of this process's own, given back when it goes. Move-only.
class MappedBuffer final {
  public:
    /// Makes |size| bytes, rounded up to a page, in |vma|, this process's root region
    /// (HandleType::VmaRoot), which outlives the buffer.
    ///
    /// Behavior: a page takes memory once it is touched, so |size| can be the most a program will
    /// need rather than what it does need.
    ///
    /// Returns:
    ///   - InvArgs: |size| is 0.
    ///   - What making or mapping the memory answers when it fails.
    [[nodiscard]]
    static auto create(ours::Uandle vma, usize size) -> ustl::Result<MappedBuffer, ours::Status>;

    MappedBuffer(MappedBuffer &&other) noexcept;
    auto operator=(MappedBuffer &&other) noexcept -> MappedBuffer &;
    MappedBuffer(MappedBuffer const &) = delete;
    auto operator=(MappedBuffer const &) -> MappedBuffer & = delete;
    ~MappedBuffer();

    /// The memory, page-aligned; empty once moved from.
    [[nodiscard]]
    auto bytes() const -> std::span<u8> {
        return m_bytes;
    }

  private:
    MappedBuffer(ours::Uandle vma, std::span<u8> bytes) : m_vma(vma), m_bytes(bytes) {}

    auto unmap() -> void;

    ours::Uandle m_vma;
    std::span<u8> m_bytes;
};
} // namespace app

#endif // #ifndef APP_MAPPED_BUFFER_HPP
