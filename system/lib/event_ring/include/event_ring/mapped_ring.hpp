/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef EVENT_RING_MAPPED_RING_HPP
#define EVENT_RING_MAPPED_RING_HPP 1

#include <ours/event_ring.hpp>
#include <ours/types.hpp>

#include <expected>
#include <utility>

#include <ecs_cap/capability.hpp>
#include <event_ring/descriptor.hpp>
#include <event_ring/ring_buffer.hpp>
#include <event_ring/router.hpp>

namespace event_ring {
[[nodiscard]]
constexpr auto slot_from_token(ours::CapToken const token) noexcept -> ecs_cap::CapSlotId {
    return ecs_cap::CapSlotId{
        .index = ours::cap_token_index(token),
        .generation = ours::cap_token_generation(token),
    };
}

[[nodiscard]]
constexpr auto token_from_slot(ecs_cap::CapSlotId const slot) noexcept -> ours::CapToken {
    return ours::pack_cap_token(slot.index, slot.generation);
}

/// Compile-time-sized direct-mapped view of an EventRing backed by a shared VmObject buffer.
///
/// Conforms directly to CoroServiceHost::pump's `submit` and `drain_completions` contract so
/// stackless C++20 service coroutines run identically over mapped shared-memory pages in Ring 3
/// and over in-memory RingRouters in host unit tests.
template <usize Capacity = ours::EVENT_RING_CAPACITY>
class MappedRingEndpoint final {
  public:
    constexpr MappedRingEndpoint(SharedRingPage<Capacity> &page,
                                 ours::CapToken const token) noexcept
        : m_page(&page), m_token(token), m_slot(slot_from_token(token)) {}

    [[nodiscard]]
    constexpr auto token() const noexcept -> ours::CapToken {
        return m_token;
    }

    [[nodiscard]]
    constexpr auto slot() const noexcept -> ecs_cap::CapSlotId {
        return m_slot;
    }

    [[nodiscard]]
    constexpr auto capacity() const noexcept -> u32 {
        return static_cast<u32>(Capacity);
    }

    [[nodiscard]]
    constexpr auto handle() const noexcept -> RingEndpointHandle {
        return RingEndpointHandle{.ring_id = {}, .cap_slot = m_slot};
    }

    [[nodiscard]]
    auto push_sq(SubmissionEntry const &sqe) noexcept -> std::expected<void, RingErr> {
        SpscRingView<SubmissionEntry> sq{m_page->sq_ctrl, m_page->sq_entries};
        return sq.try_push(sqe);
    }

    [[nodiscard]]
    auto submit(SandboxId const /*unused*/, RingEndpointHandle const /*unused*/,
                SubmissionEntry const &sqe) noexcept -> std::expected<void, RingErr> {
        return push_sq(sqe);
    }

    template <typename Fn>
    [[nodiscard]]
    auto drain_cq(usize const budget, Fn &&consume) noexcept -> std::expected<usize, RingErr> {
        SpscRingView<CompletionEntry> cq{m_page->cq_ctrl, m_page->cq_entries};
        return cq.drain(budget, std::forward<Fn>(consume));
    }

    template <typename Fn>
    [[nodiscard]]
    auto drain_completions(RingEndpointHandle const /*unused*/, usize const budget,
                           Fn &&consume) noexcept -> std::expected<usize, RingErr> {
        return drain_cq(budget, std::forward<Fn>(consume));
    }

  private:
    SharedRingPage<Capacity> *m_page;
    ours::CapToken m_token;
    ecs_cap::CapSlotId m_slot;
};

/// Runtime-capacity direct-mapped view of an EventRing (`16..256` entries) backed by a contiguous
/// mapped shared-memory region.
class DynamicMappedRing final {
  public:
    DynamicMappedRing() = default;

    DynamicMappedRing(void *const base, u32 const capacity, ours::CapToken const token) noexcept
        : m_view(base, capacity), m_token(token), m_slot(slot_from_token(token)) {}

    [[nodiscard]]
    constexpr auto valid() const noexcept -> bool {
        return m_view.valid() && m_slot.alive();
    }

    [[nodiscard]]
    constexpr auto token() const noexcept -> ours::CapToken {
        return m_token;
    }

    [[nodiscard]]
    constexpr auto slot() const noexcept -> ecs_cap::CapSlotId {
        return m_slot;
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
    constexpr auto handle() const noexcept -> RingEndpointHandle {
        return RingEndpointHandle{.ring_id = {}, .cap_slot = m_slot};
    }

    [[nodiscard]]
    auto push_sq(SubmissionEntry const &sqe) noexcept -> std::expected<void, RingErr> {
        return m_view.sq_view().try_push(sqe);
    }

    [[nodiscard]]
    auto submit(SandboxId const /*unused*/, RingEndpointHandle const /*unused*/,
                SubmissionEntry const &sqe) noexcept -> std::expected<void, RingErr> {
        return push_sq(sqe);
    }

    template <typename Fn>
    [[nodiscard]]
    auto drain_cq(usize const budget, Fn &&consume) noexcept -> std::expected<usize, RingErr> {
        return m_view.cq_view().drain(budget, std::forward<Fn>(consume));
    }

    template <typename Fn>
    [[nodiscard]]
    auto drain_completions(RingEndpointHandle const /*unused*/, usize const budget,
                           Fn &&consume) noexcept -> std::expected<usize, RingErr> {
        return drain_cq(budget, std::forward<Fn>(consume));
    }

  private:
    DynamicRingView m_view{};
    ours::CapToken m_token = ours::CapToken::Invalid;
    ecs_cap::CapSlotId m_slot{};
};
} // namespace event_ring

#endif // #ifndef EVENT_RING_MAPPED_RING_HPP
