/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_RING_BUFFER_HPP
#define EVENT_RING_RING_BUFFER_HPP 1

#include <ours/types.hpp>

#include <atomic>
#include <expected>
#include <span>
#include <type_traits>

#include <cstddef>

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
static_assert(sizeof(RingControl) == 256);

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

    /// Returns the number of queued entries ready to consume without advancing `head`.
    [[nodiscard]]
    auto available() const noexcept -> std::expected<u32, RingErr> {
        if (!valid_shape()) {
            return std::unexpected(RingErr::CorruptedRing);
        }
        auto const head = m_control.head.load(std::memory_order_relaxed);
        auto const tail = m_control.tail.load(std::memory_order_acquire);
        auto const count = tail - head;
        if (count > m_control.capacity) {
            return std::unexpected(RingErr::CorruptedRing);
        }
        return count;
    }

    /// Copies the entry at `head + offset` onto the caller's stack once for TOCTOU-free validation
    /// before committing `head`.
    [[nodiscard]]
    auto peek_at(u32 const offset) const noexcept -> Entry {
        auto const head = m_control.head.load(std::memory_order_relaxed);
        return m_entries[(head + offset) & m_mask];
    }

    /// Advances `head` across `count` already-accepted entries with `release` ordering.
    auto advance_head(u32 const count) noexcept -> void {
        if (count == 0u) {
            return;
        }
        auto const head = m_control.head.load(std::memory_order_relaxed);
        m_control.head.store(head + count, std::memory_order_release);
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
        auto const avail = available();
        if (!avail.has_value()) {
            return std::unexpected(avail.error());
        }
        auto const take = *avail < budget ? static_cast<usize>(*avail) : budget;
        for (usize i = 0; i < take; ++i) {
            Entry const local_copy = peek_at(static_cast<u32>(i));
            consume(local_copy);
        }
        advance_head(static_cast<u32>(take));
        return take;
    }

  private:
    RingControl &m_control;
    std::span<Entry> m_entries;
    u32 m_mask;
};

/// Compile-time-sized shared-memory layout holding one EventRing's submission and completion rings.
///
/// Byte-for-byte identical to `DynamicRingView` for every power-of-two `Capacity`:
/// - `[0, 256)`: `sq_ctrl`
/// - `[256, 512)`: `cq_ctrl`
/// - `[512, 512 + Capacity * 64)`: `sq_entries`
/// - `[512 + Capacity * 64, 512 + Capacity * 128)`: `cq_entries`
template <usize Capacity = 16>
struct alignas(64) SharedRingPage {
    static_assert(Capacity > 0 && (Capacity & (Capacity - 1u)) == 0u);

    RingControl sq_ctrl{.capacity = static_cast<u32>(Capacity)};
    RingControl cq_ctrl{.capacity = static_cast<u32>(Capacity)};
    std::array<SubmissionEntry, Capacity> sq_entries{};
    std::array<CompletionEntry, Capacity> cq_entries{};

    auto reset() noexcept -> void {
        sq_ctrl.capacity = static_cast<u32>(Capacity);
        sq_ctrl.flags = 0;
        sq_ctrl.head.store(0u, std::memory_order_relaxed);
        sq_ctrl.tail.store(0u, std::memory_order_relaxed);
        sq_ctrl.dropped.store(0u, std::memory_order_relaxed);

        cq_ctrl.capacity = static_cast<u32>(Capacity);
        cq_ctrl.flags = 0;
        cq_ctrl.head.store(0u, std::memory_order_relaxed);
        cq_ctrl.tail.store(0u, std::memory_order_relaxed);
        cq_ctrl.dropped.store(0u, std::memory_order_relaxed);
    }
};
static_assert(sizeof(SharedRingPage<16>) == 2560);

/// Runtime-capacity shared-memory view over a contiguous mapped EventRing buffer (`16..256`
/// entries), sharing the exact binary layout of `SharedRingPage<Capacity>`.
class DynamicRingView final {
  public:
    static constexpr usize SQ_CTRL_OFFSET = 0;
    static constexpr usize CQ_CTRL_OFFSET = sizeof(RingControl);
    static constexpr usize ENTRIES_OFFSET = 2u * sizeof(RingControl);

    DynamicRingView() = default;

    DynamicRingView(void *const base, u32 const capacity) noexcept
        : m_base(static_cast<std::byte *>(base)), m_capacity(capacity) {}

    [[nodiscard]]
    constexpr auto valid() const noexcept -> bool {
        return m_base != nullptr && m_capacity > 0u && (m_capacity & (m_capacity - 1u)) == 0u;
    }

    [[nodiscard]]
    constexpr auto capacity() const noexcept -> u32 {
        return m_capacity;
    }

    [[nodiscard]]
    auto sq_ctrl() const noexcept -> RingControl & {
        return *reinterpret_cast<RingControl *>(m_base + SQ_CTRL_OFFSET);
    }

    [[nodiscard]]
    auto cq_ctrl() const noexcept -> RingControl & {
        return *reinterpret_cast<RingControl *>(m_base + CQ_CTRL_OFFSET);
    }

    [[nodiscard]]
    auto sq_entries() const noexcept -> std::span<SubmissionEntry> {
        auto *const ptr = reinterpret_cast<SubmissionEntry *>(m_base + ENTRIES_OFFSET);
        return std::span<SubmissionEntry>{ptr, m_capacity};
    }

    [[nodiscard]]
    auto cq_entries() const noexcept -> std::span<CompletionEntry> {
        auto *const ptr = reinterpret_cast<CompletionEntry *>(
            m_base + ENTRIES_OFFSET + static_cast<usize>(m_capacity) * sizeof(SubmissionEntry));
        return std::span<CompletionEntry>{ptr, m_capacity};
    }

    [[nodiscard]]
    auto sq_view() const noexcept -> SpscRingView<SubmissionEntry> {
        return SpscRingView<SubmissionEntry>{sq_ctrl(), sq_entries()};
    }

    [[nodiscard]]
    auto cq_view() const noexcept -> SpscRingView<CompletionEntry> {
        return SpscRingView<CompletionEntry>{cq_ctrl(), cq_entries()};
    }

    auto reset() const noexcept -> void {
        auto &sq = sq_ctrl();
        sq.capacity = m_capacity;
        sq.flags = 0;
        sq.head.store(0u, std::memory_order_relaxed);
        sq.tail.store(0u, std::memory_order_relaxed);
        sq.dropped.store(0u, std::memory_order_relaxed);

        auto &cq = cq_ctrl();
        cq.capacity = m_capacity;
        cq.flags = 0;
        cq.head.store(0u, std::memory_order_relaxed);
        cq.tail.store(0u, std::memory_order_relaxed);
        cq.dropped.store(0u, std::memory_order_relaxed);

        auto const sq_span = sq_entries();
        for (auto &e: sq_span) {
            e = SubmissionEntry{};
        }
        auto const cq_span = cq_entries();
        for (auto &e: cq_span) {
            e = CompletionEntry{};
        }
    }

  private:
    std::byte *m_base = nullptr;
    u32 m_capacity = 0;
};
static_assert(offsetof(SharedRingPage<16>, sq_ctrl) == DynamicRingView::SQ_CTRL_OFFSET);
static_assert(offsetof(SharedRingPage<16>, cq_ctrl) == DynamicRingView::CQ_CTRL_OFFSET);
static_assert(offsetof(SharedRingPage<16>, sq_entries) == DynamicRingView::ENTRIES_OFFSET);
} // namespace event_ring

#endif // #ifndef EVENT_RING_RING_BUFFER_HPP
