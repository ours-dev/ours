/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_EVENT_RING_RESERVATION_HPP
#define OURS_OBJECT_EVENT_RING_RESERVATION_HPP 1

#include <ours/event_ring.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

#include <ustl/option.hpp>
#include <ustl/rc.hpp>

namespace ours::object {
class EventRingDispatcher;
class HandleTable;

/// Slots set aside on a ring's completion queue, for completions that come later: an interrupt's, a
/// timer's, the answer to a call. Whoever holds one can always queue its completion, whatever else
/// fills the ring, and gives the slot back by letting go of this.
///
/// Made by EventRingDispatcher::reserve(). It keeps the ring object alive, closed or not. post(),
/// post_and_keep(), is_unread() and give_back() may be called in interrupt context and under a spin
/// lock. Destroying one, or assigning over it, may drop the last reference to the ring, so that is
/// for thread context with no spin lock held: what runs in an interrupt gives the slots back and
/// leaves the rest to its owner.
class EventRingReservation final {
    using Self = EventRingReservation;

  public:
    // Out of line with the rest, where the ring is complete.
    EventRingReservation();
    EventRingReservation(Self &&other) noexcept;
    auto operator=(Self &&other) noexcept -> Self &;
    ~EventRingReservation();

    EventRingReservation(Self const &) = delete;
    auto operator=(Self const &) -> Self & = delete;

    /// Whether a slot is held.
    explicit operator bool() const {
        return m_num_slots != 0;
    }

    [[nodiscard]]
    auto num_slots() const -> u32 {
        return m_num_slots;
    }

    /// The ring the slots are on; empty for a reservation that never held any.
    [[nodiscard]]
    auto ring() const -> ustl::Arc<EventRingDispatcher> const & {
        return m_ring;
    }

    /// Splits one slot off.
    ///
    /// Pre:
    ///   - a slot is held.
    [[nodiscard]]
    auto take_one() -> Self;

    /// Queues |cqe| in one of the slots, which is used up.
    ///
    /// Behavior: when |expected_receiver| is non-null, requires it to be the ring's current
    /// receiver under the ring lock.
    ///
    /// Returns:
    ///   - Ok: the completion is on the queue.
    ///   - ShouldWait: |expected_receiver| does not match the ring's receiver. The slot is kept.
    ///   - PeerClosed: the ring has closed. Nobody is left to read it, and the slot is gone too.
    ///   - BadState: the program has spoilt the ring's shared words. The slot is given back.
    ///
    /// Pre:
    ///   - a slot is held.
    auto post(CompletionEntry const &cqe, HandleTable const *expected_receiver = nullptr) -> Status;

    /// Queues |cqe| in one of the slots and keeps it set aside for the next, which the caller sends
    /// only once this one has been read (is_unread()), so the two never need a slot each.
    ///
    /// Returns:
    ///   - its position on the queue, for is_unread(); none when post() would fail.
    ///
    /// Pre:
    ///   - a slot is held.
    [[nodiscard]]
    auto post_and_keep(CompletionEntry const &cqe) -> ustl::Option<u32>;

    /// Whether the completion at |position| is still on the queue of an open ring, as far as the
    /// ring's owner has published.
    [[nodiscard]]
    auto is_unread(u32 position) const -> bool;

    /// Returns the slots to the ring, and keeps the reference to it.
    auto give_back() -> void;

  private:
    friend class EventRingDispatcher;

    EventRingReservation(ustl::Arc<EventRingDispatcher> ring, u32 num_slots, bool holds_call);

    ustl::Arc<EventRingDispatcher> m_ring;
    u32 m_num_slots = 0;
    /// A place among the ring's unanswered calls comes with the slot (EventRingDispatcher::For).
    bool m_holds_call = false;
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_EVENT_RING_RESERVATION_HPP
