/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/object/badge.hpp>
#include <ours/object/event_ring_dispatcher.hpp>

namespace ours::object {
auto Badge::revoke() -> bool {
    Guard const guard{m_lock, IrqSave};
    return !m_revoked.exchange(true, std::memory_order_acq_rel);
}

auto Badge::add_calls(ustl::util::Key<EventRingDispatcher>, std::span<CallSlot *const> const slots)
    -> bool {
    if (slots.empty()) {
        return !is_revoked();
    }
    Guard const guard{m_lock, IrqSave};
    if (is_revoked()) {
        return false;
    }
    for (auto *const slot: slots) {
        m_calls.push_back(*slot);
    }
    return true;
}

auto Badge::remove_calls(ustl::util::Key<EventRingDispatcher>,
                         std::span<CallSlot *const> const slots) -> void {
    Guard const guard{m_lock, IrqSave};
    for (auto *const slot: slots) {
        m_calls.erase(*slot);
    }
}

auto Badge::cancel_calls() -> void {
    for (;;) {
        ustl::Arc<EventRingDispatcher> ring;
        u32 serial = 0;
        {
            Guard const guard{m_lock, IrqSave};
            auto front = m_calls.front();
            if (!front) {
                return;
            }
            // Alive: a ring ends its calls as it closes, which its last holder waits for.
            ring = ustl::Arc<EventRingDispatcher>::adopt(front->ring);
            serial = front->serial;
        }
        // With the badge's lock let go, since the ring's comes first. Its server, or its closing,
        // may take the call meanwhile, and then it is off the list as well.
        if (auto call = ring->take_call(serial)) {
            call->fail(Status::Cancelled);
        }
    }
}
} // namespace ours::object
