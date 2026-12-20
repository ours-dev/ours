/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_RING_BUFFER_HPP
#define EVENT_RING_RING_BUFFER_HPP 1

#include <ours/types.hpp>

#include <atomic>
#include <expected>
#include <span>
#include <type_traits>

#include <event_ring/descriptor.hpp>

namespace event_ring {
/// Cache-line-isolated shared-memory ring indices.
///
/// The producer advances |tail| and the consumer advances |head|. Because the control block may
/// reside in memory mapped writable by an untrusted peer, every consumer/producer step checks that
/// `tail - head <= capacity` before indexing into the ring array.
struct alignas(64) RingControl {
    u32 capacity = 0;
    u32 flags = 0;

    alignas(64) std::atomic<u32> head{0};
    alignas(64) std::atomic<u32> tail{0};
    alignas(64) std::atomic<u32> dropped{0};
};

template <typename Entry>
    requires std::is_trivially_copyable_v<Entry>
class SpscRingView final {
  public:
    constexpr SpscRingView(RingControl &control, std::span<Entry> const entries) noexcept
        : m_control(control), m_entries(entries), m_mask(static_cast<u32>(entries.size() - 1u)) {}

    [[nodiscard]]
    auto valid_shape() const noexcept -> bool {
        auto const n = m_entries.size();
        return n > 0 && (n & (n - 1u)) == 0u && m_control.capacity == static_cast<u32>(n);
    }

    [[nodiscard]]
    auto try_push(Entry const &entry) noexcept -> std::expected<void, RingErr> {
        if (!valid_shape()) {
            return std::unexpected(RingErr::CorruptedRing);
        }
        auto const head = m_control.head.load(std::memory_order_acquire);
        auto const tail = m_control.tail.load(std::memory_order_relaxed);
        auto const used = tail - head;
        if (used > m_control.capacity) {
            return std::unexpected(RingErr::CorruptedRing);
        }
        if (used == m_control.capacity) {
            m_control.dropped.fetch_add(1u, std::memory_order_relaxed);
            return std::unexpected(RingErr::RingFull);
        }
        m_entries[tail & m_mask] = entry;
        m_control.tail.store(tail + 1u, std::memory_order_release);
        return {};
    }

    /// Drains up to |budget| entries, copying each descriptor onto the local stack before invoking
    /// |consume| so concurrent tampering in shared memory cannot cause a double-fetch bug.
    template <typename Fn>
    [[nodiscard]]
    auto drain(usize const budget, Fn &&consume) noexcept -> std::expected<usize, RingErr> {
        if (!valid_shape()) {
            return std::unexpected(RingErr::CorruptedRing);
        }
        auto const head = m_control.head.load(std::memory_order_relaxed);
        auto const tail = m_control.tail.load(std::memory_order_acquire);
        auto const available = tail - head;
        if (available > m_control.capacity) {
            return std::unexpected(RingErr::CorruptedRing);
        }
        auto const take = available < budget ? static_cast<usize>(available) : budget;
        for (usize i = 0; i < take; ++i) {
            Entry const local_copy = m_entries[(head + static_cast<u32>(i)) & m_mask];
            consume(local_copy);
        }
        m_control.head.store(head + static_cast<u32>(take), std::memory_order_release);
        return take;
    }

  private:
    RingControl &m_control;
    std::span<Entry> m_entries;
    u32 m_mask;
};
} // namespace event_ring

#endif // #ifndef EVENT_RING_RING_BUFFER_HPP
