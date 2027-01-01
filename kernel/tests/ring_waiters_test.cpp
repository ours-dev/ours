/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// RingWaiters.*: a wakeup that comes between a waiter's look at its condition and its park. The
// window is a few instructions wide in the event ring, so these open it by hand: the calls a
// waiter, a waker and a second waiter make, in the order that matters, on one thread.
//
// What a ring does with them is in event_ring_test.cpp.
#include <ours/status.hpp>
#include <ours/time/clock.hpp>

#include <event_ring_k/ring_waiters.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using event_ring_k::RingWaiters;

    /// Long enough for a park that is not woken to end by itself.
    auto shortly() -> time::Deadline {
        return time::Deadline::at(time::SteadyClock::now() + Milliseconds(5));
    }

    KTEST(RingWaiters, AWakeupBeforeTheParkEndsTheWait) {
        RingWaiters waiters;
        auto const waiting = waiters.enter();
        waiters.wake_all();
        EXPECT_OK(waiting.park(shortly()));
    }

    // The second waiter is a sender that finds the queue full, or a thread of the next ring in the
    // slot. The first has its wakeup still to come.
    KTEST(RingWaiters, ALaterWaiterTakesNoWakeupBack) {
        RingWaiters waiters;
        auto const first = waiters.enter();
        waiters.wake_all();
        auto const second = waiters.enter();
        EXPECT_EQ(Status::TimeOut, second.park(shortly()));
        EXPECT_OK(first.park(shortly()));
    }

    KTEST(RingWaiters, AWaiterThatLeavesTakesNoWakeupFromTheRest) {
        RingWaiters waiters;
        auto const stays = waiters.enter();
        {
            auto const leaves = waiters.enter();
        }
        waiters.wake_all();
        EXPECT_OK(stays.park(shortly()));
    }
} // namespace
} // namespace ours
