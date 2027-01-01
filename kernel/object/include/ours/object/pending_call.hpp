/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_PENDING_CALL_HPP
#define OURS_OBJECT_PENDING_CALL_HPP 1

#include <ours/object/event_ring_reservation.hpp>
#include <ours/types.hpp>

#include <ustl/collections/intrusive/list.hpp>
#include <ustl/rc.hpp>

namespace ours::object {
class Badge;

/// A call a server has still to answer. Whoever takes it off its ring owes the caller one
/// completion: the server's answer, or fail().
///
/// Letting go of one is for thread context with no spin lock held, as for its reservation.
struct PendingCall {
    /// The slot the caller set aside for the answer, on the ring it is to come to.
    EventRingReservation answer;
    u32 correlation_id = 0;
    /// The badge the call was made under, kept so that its list of calls outlives them.
    ustl::Arc<Badge> badge;

    /// Tells the caller that nobody will answer, and why.
    auto fail(Status why) -> void;
};

/// A place on a server's ring for a call. Guarded by the ring's lock, and the hook by the badge's as
/// well: the badge lists the calls made under it, so a revocation finds them.
struct CallSlot {
    PendingCall call;
    /// The ring this place is on, fixed.
    EventRingDispatcher *ring = nullptr;
    /// The call's number among those its ring has taken (ReplyName::serial()).
    u32 serial = 0;

    ustl::collections::intrusive::ListMemberHook<> m_badge_hook;
    USTL_DECLARE_HOOK_OPTION(CallSlot, m_badge_hook, BadgeOption);
    USTL_DECLARE_LIST(CallSlot, BadgeList, BadgeOption);
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_PENDING_CALL_HPP
