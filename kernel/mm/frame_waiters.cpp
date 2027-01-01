/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/priv/frame_waiters.hpp>

#include <gktl/counter.hpp>

namespace ours::mm {
namespace {
    /// Returns to a zone's buddy that brought the zone back to admitting a
    /// frame at Low, and so woke a waiter.
    GKTL_COUNTER(PM_ZONE_RELIEF, "pm.zone.relief");

    /// Built with the other global objects, ahead of the first frame that is given to a zone.
    FrameWaiters WAITERS;
} // namespace

auto FrameWaiters::get() -> Self & {
    return WAITERS;
}

auto FrameWaiters::relieve() -> void {
    PM_ZONE_RELIEF.add(1);
    wake_one();
}

} // namespace ours::mm
