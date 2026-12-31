/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/vdso.hpp>
#include <ours/vma.hpp>
#include <ours/vmo.hpp>

#include <limits>
#include <utility>

#include <app/mapped_buffer.hpp>
#include <ustl/mem/align.hpp>

namespace app {
using ours::Status;
using ours::Uandle;
using ours::VmOptions;

auto MappedBuffer::create(Uandle const vma, usize const size)
    -> ustl::Result<MappedBuffer, Status> {
    constexpr auto PAGE_SIZE = usize{4096};
    if (size == 0) {
        return ustl::err(Status::InvArgs);
    }
    if (size > std::numeric_limits<usize>::max() - (PAGE_SIZE - 1)) {
        return ustl::err(Status::OutOfRange);
    }
    auto const rounded = ustl::round_up(size, PAGE_SIZE);
    auto vmo = Uandle::Invalid;
    if (auto const status = ours::vmo_create(rounded, ours::VmoOptions::None, &vmo);
        status != Status::Ok) {
        return ustl::err(status);
    }
    auto at = ours::VirtAddr{};
    auto const status =
        ours::vma_map(vma, VmOptions::PermRead | VmOptions::PermWrite, 0, vmo, 0, rounded, &at);
    // The mapping keeps the memory.
    auto _ = ours::uandle_close(vmo);
    if (status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(MappedBuffer{vma, {reinterpret_cast<u8 *>(std::to_underlying(at)), rounded}});
}

MappedBuffer::MappedBuffer(MappedBuffer &&other) noexcept
    : m_vma(other.m_vma), m_bytes(std::exchange(other.m_bytes, {})) {}

auto MappedBuffer::operator=(MappedBuffer &&other) noexcept -> MappedBuffer & {
    if (this != &other) {
        unmap();
        m_vma = other.m_vma;
        m_bytes = std::exchange(other.m_bytes, {});
    }
    return *this;
}

MappedBuffer::~MappedBuffer() {
    unmap();
}

auto MappedBuffer::unmap() -> void {
    if (m_bytes.empty()) {
        return;
    }
    // The range is a mapping of this object's own, so unmapping it does not fail.
    auto _ = ours::vma_unmap(m_vma, ours::VirtAddr{reinterpret_cast<usize>(m_bytes.data())},
                             m_bytes.size());
}
} // namespace app
