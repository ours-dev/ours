/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_OWNED_RING_HPP
#define EVENT_RING_OWNED_RING_HPP 1

#include <ours/event_ring.hpp>
#include <ours/handle.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vma.hpp>

#include <expected>
#include <utility>

namespace event_ring {
/// RAII owner of a mapped userspace `EventRing` managing creation, VMA mapping, and teardown.
///
/// Access the underlying `ours::EventRingView` through `view()`, `operator->()`, or `operator*()`:
///
/// ```cpp
/// auto ring = event_ring::OwnedEventRing::create(vma_root).value();
/// auto _ = ring->bind_interrupt(irq, IRQ_KEY);
/// if (ring->wait() == ours::Status::Ok) {
///     auto _ = ring->drain_cq([&](ours::CompletionEntry const &cqe) { ... });
/// }
/// ```
class OwnedEventRing final {
  public:
    constexpr OwnedEventRing() = default;

    OwnedEventRing(OwnedEventRing const &) = delete;
    auto operator=(OwnedEventRing const &) -> OwnedEventRing & = delete;

    OwnedEventRing(OwnedEventRing &&other) noexcept
        : m_vma_root(std::exchange(other.m_vma_root, ours::Uandle::Invalid))
        , m_mapped_addr(std::exchange(other.m_mapped_addr, ours::VirtAddr{}))
        , m_mapped_bytes(std::exchange(other.m_mapped_bytes, 0u))
        , m_view(std::exchange(other.m_view, ours::EventRingView{})) {}

    auto operator=(OwnedEventRing &&other) noexcept -> OwnedEventRing & {
        if (this != &other) {
            reset();
            m_vma_root = std::exchange(other.m_vma_root, ours::Uandle::Invalid);
            m_mapped_addr = std::exchange(other.m_mapped_addr, ours::VirtAddr{});
            m_mapped_bytes = std::exchange(other.m_mapped_bytes, 0u);
            m_view = std::exchange(other.m_view, ours::EventRingView{});
        }
        return *this;
    }

    ~OwnedEventRing() {
        reset();
    }

    /// Creates an `EventRing` with |options| and maps its backing VMO into |vma_root|.
    [[nodiscard]]
    static auto
    create(ours::Uandle const vma_root,
           ours::EventRingCreateOptions const options = ours::EventRingCreateOptions::None) noexcept
        -> std::expected<OwnedEventRing, ours::Status> {
        auto const cap_count = ours::event_ring_capacity_from_options(options);
        if (cap_count == 0u || vma_root == ours::Uandle::Invalid) {
            return std::unexpected(ours::Status::InvArgs);
        }
        auto const map_bytes = ours::event_ring_vmo_bytes_for_capacity(cap_count);
        ours::Uandle ring = ours::Uandle::Invalid;
        ours::Uandle ring_vmo = ours::Uandle::Invalid;
        auto const st = ours::event_ring_create(options, &ring, &ring_vmo);
        if (st != ours::Status::Ok) {
            return std::unexpected(st);
        }

        ours::VirtAddr addr{};
        auto const map_st =
            ours::vma_map(vma_root, ours::VmOptions::PermRead | ours::VmOptions::PermWrite, 0,
                          ring_vmo, 0, map_bytes, &addr);
        auto _ = ours::uandle_close(ring_vmo);
        if (map_st != ours::Status::Ok) {
            auto _ = ours::uandle_close(ring);
            return std::unexpected(map_st);
        }

        ours::EventRingView view{reinterpret_cast<void *>(std::to_underlying(addr)),
                                 static_cast<u32>(cap_count), ring};
        return OwnedEventRing{vma_root, addr, map_bytes, view};
    }

    /// Reports whether this object owns a live mapped `EventRing`.
    [[nodiscard]]
    constexpr auto valid() const noexcept -> bool {
        return m_view.valid();
    }

    /// Returns the owned `EventRing` handle.
    [[nodiscard]]
    constexpr auto handle() const noexcept -> ours::Uandle {
        return m_view.handle();
    }

    /// Returns the slot capacity of the submission and completion queues.
    [[nodiscard]]
    constexpr auto capacity() const noexcept -> u32 {
        return m_view.capacity();
    }

    /// Returns a mutable reference to the underlying `ours::EventRingView`.
    [[nodiscard]]
    constexpr auto view() noexcept -> ours::EventRingView & {
        return m_view;
    }

    /// Returns a const reference to the underlying `ours::EventRingView`.
    [[nodiscard]]
    constexpr auto view() const noexcept -> ours::EventRingView const & {
        return m_view;
    }

    /// Direct member access to the underlying `ours::EventRingView`.
    [[nodiscard]]
    constexpr auto operator->() noexcept -> ours::EventRingView * {
        return &m_view;
    }

    /// Const direct member access to the underlying `ours::EventRingView`.
    [[nodiscard]]
    constexpr auto operator->() const noexcept -> ours::EventRingView const * {
        return &m_view;
    }

    /// Dereferences to the underlying `ours::EventRingView`.
    [[nodiscard]]
    constexpr auto operator*() noexcept -> ours::EventRingView & {
        return m_view;
    }

    /// Const dereferences to the underlying `ours::EventRingView`.
    [[nodiscard]]
    constexpr auto operator*() const noexcept -> ours::EventRingView const & {
        return m_view;
    }

    /// Unmaps the shared ring buffer and closes the `EventRing` handle if owned.
    auto reset() noexcept -> void {
        auto const ring = m_view.handle();
        if (m_vma_root != ours::Uandle::Invalid && m_mapped_bytes != 0u) {
            auto _ = ours::vma_unmap(m_vma_root, m_mapped_addr, m_mapped_bytes);
        }
        if (ring != ours::Uandle::Invalid) {
            auto _ = ours::uandle_close(ring);
        }
        m_vma_root = ours::Uandle::Invalid;
        m_mapped_addr = ours::VirtAddr{};
        m_mapped_bytes = 0u;
        m_view = ours::EventRingView{};
    }

  private:
    constexpr OwnedEventRing(ours::Uandle const vma_root, ours::VirtAddr const addr,
                             usize const bytes, ours::EventRingView const view) noexcept
        : m_vma_root(vma_root), m_mapped_addr(addr), m_mapped_bytes(bytes), m_view(view) {}

    ours::Uandle m_vma_root = ours::Uandle::Invalid;
    ours::VirtAddr m_mapped_addr{};
    usize m_mapped_bytes = 0;
    ours::EventRingView m_view{};
};
} // namespace event_ring

#endif // #ifndef EVENT_RING_OWNED_RING_HPP
