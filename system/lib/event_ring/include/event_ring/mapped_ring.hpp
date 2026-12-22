/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_MAPPED_RING_HPP
#define EVENT_RING_MAPPED_RING_HPP 1

#include <ours/event_ring.hpp>
#include <ours/types.hpp>

#include <expected>
#include <utility>

#include <event_ring/descriptor.hpp>
#include <event_ring/ring_buffer.hpp>

namespace event_ring {
/// Compile-time-sized direct-mapped view of an EventRing backed by a shared VmObject buffer.
///
/// Conforms directly to CoroServiceHost::pump's `submit` and `drain_completions` contract so
/// stackless C++20 service coroutines run identically over mapped shared-memory pages in Ring 3
/// and over in-memory RingRouters in host unit tests.
template <usize Capacity = ours::EVENT_RING_CAPACITY>
class MappedRingEndpoint final {
  public:
    constexpr MappedRingEndpoint(SharedRingPage<Capacity> &page,
                                 ours::Uandle const ring_handle) noexcept
        : m_page(&page), m_handle(ring_handle) {}

    [[nodiscard]]
    constexpr auto handle() const noexcept -> ours::Uandle {
        return m_handle;
    }

    [[nodiscard]]
    constexpr auto capacity() const noexcept -> u32 {
        return static_cast<u32>(Capacity);
    }

    [[nodiscard]]
    auto push_sq(SubmissionEntry const &sqe) noexcept -> std::expected<void, RingErr> {
        SpscRingView<SubmissionEntry> sq{m_page->sq_ctrl, m_page->sq_entries};
        return sq.try_push(sqe);
    }

    template <typename Sb, typename Ep>
    [[nodiscard]]
    auto submit(Sb const /*unused*/, Ep const /*unused*/, SubmissionEntry const &sqe) noexcept
        -> std::expected<void, RingErr> {
        return push_sq(sqe);
    }

    template <typename Fn>
    [[nodiscard]]
    auto drain_cq(usize const budget, Fn &&consume) noexcept -> std::expected<usize, RingErr> {
        SpscRingView<CompletionEntry> cq{m_page->cq_ctrl, m_page->cq_entries};
        return cq.drain(budget, std::forward<Fn>(consume));
    }

    template <typename Ep, typename Fn>
    [[nodiscard]]
    auto drain_completions(Ep const /*unused*/, usize const budget, Fn &&consume) noexcept
        -> std::expected<usize, RingErr> {
        return drain_cq(budget, std::forward<Fn>(consume));
    }

  private:
    SharedRingPage<Capacity> *m_page = nullptr;
    ours::Uandle m_handle = ours::Uandle::Invalid;
};

/// Runtime-capacity direct-mapped view of an EventRing (`16..256` entries) backed by a contiguous
/// mapped shared-memory region.
class DynamicMappedRing final {
  public:
    DynamicMappedRing() = default;

    DynamicMappedRing(void *const base, u32 const capacity, ours::Uandle const ring_handle) noexcept
        : m_view(base, capacity), m_handle(ring_handle) {}

    [[nodiscard]]
    constexpr auto valid() const noexcept -> bool {
        return m_view.valid() && m_handle != ours::Uandle::Invalid;
    }

    [[nodiscard]]
    constexpr auto handle() const noexcept -> ours::Uandle {
        return m_handle;
    }

    [[nodiscard]]
    constexpr auto capacity() const noexcept -> u32 {
        return m_view.capacity();
    }

    [[nodiscard]]
    constexpr auto view() const noexcept -> DynamicRingView {
        return m_view;
    }

    [[nodiscard]]
    auto push_sq(SubmissionEntry const &sqe) noexcept -> std::expected<void, RingErr> {
        return m_view.sq_view().try_push(sqe);
    }

    template <typename Sb, typename Ep>
    [[nodiscard]]
    auto submit(Sb const /*unused*/, Ep const /*unused*/, SubmissionEntry const &sqe) noexcept
        -> std::expected<void, RingErr> {
        return push_sq(sqe);
    }

    template <typename Fn>
    [[nodiscard]]
    auto drain_cq(usize const budget, Fn &&consume) noexcept -> std::expected<usize, RingErr> {
        return m_view.cq_view().drain(budget, std::forward<Fn>(consume));
    }

    template <typename Ep, typename Fn>
    [[nodiscard]]
    auto drain_completions(Ep const /*unused*/, usize const budget, Fn &&consume) noexcept
        -> std::expected<usize, RingErr> {
        return drain_cq(budget, std::forward<Fn>(consume));
    }

  private:
    DynamicRingView m_view{};
    ours::Uandle m_handle = ours::Uandle::Invalid;
};
} // namespace event_ring

#endif // #ifndef EVENT_RING_MAPPED_RING_HPP
