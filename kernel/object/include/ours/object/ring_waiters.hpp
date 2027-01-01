/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_RING_WAITERS_HPP
#define OURS_OBJECT_RING_WAITERS_HPP 1

#include <ours/status.hpp>
#include <ours/task/wait_queue.hpp>
#include <ours/time/timer.hpp>
#include <ours/types.hpp>

#include <atomic>

namespace ours::object {
/// The threads that wait at one event ring for one thing, its completions or its free room, and the
/// wakeups sent to them.
///
/// Two counters, and neither is ever reset. m_count is how many waits are under way, so a wakeup
/// nobody waits for costs one load. m_wakes counts the wakeups sent; a wait remembers the count it
/// began with and does not park once that has moved on, so a wakeup that comes between a look at
/// the condition and the park is not lost, and no other waiter can take it back.
///
/// A wakeup means "look again", never "it is there".
class RingWaiters final {
  public:
    /// One wait, counted from RingWaiters::enter() until it is destroyed.
    class Waiting final {
      public:
        ~Waiting() {
            m_waiters.m_count.fetch_sub(1u, std::memory_order_relaxed);
        }

        Waiting(Waiting const &) = delete;
        auto operator=(Waiting const &) -> Waiting & = delete;

        /// Parks the current thread until a wakeup sent since enter(), or |deadline|.
        ///
        /// Returns:
        ///   - Ok: there was a wakeup; the condition may hold or not.
        ///   - TimeOut: |deadline| passed without one.
        ///   - otherwise the status of the signal that ended the park.
        [[nodiscard]]
        auto park(time::Deadline const &deadline) const -> Status;

      private:
        friend class RingWaiters;

        Waiting(RingWaiters &waiters, u32 const wakes_seen)
            : m_waiters(waiters), m_wakes_seen(wakes_seen) {}

        RingWaiters &m_waiters;
        u32 const m_wakes_seen;
    };

    RingWaiters() = default;
    RingWaiters(RingWaiters const &) = delete;
    auto operator=(RingWaiters const &) -> RingWaiters & = delete;

    /// Begins a wait.
    ///
    /// Behavior: a wakeup sent from here on ends it. The caller looks at its condition after this
    /// call, or before it under a lock that every sender of a wakeup takes to change the condition.
    [[nodiscard]]
    auto enter() -> Waiting {
        m_count.fetch_add(1u, std::memory_order_seq_cst);
        return Waiting{*this, m_wakes.load(std::memory_order_acquire)};
    }

    /// Ends every wait under way, parked or about to be.
    ///
    /// Behavior: may be called in interrupt context and under the ring's lock.
    FORCE_INLINE
    auto wake_all() -> void {
        if (m_count.load(std::memory_order_seq_cst) != 0u) {
            wake_counted();
        }
    }

  private:
    auto wake_counted() -> void;

    std::atomic<u32> m_count{0};
    /// Written under the queue's lock.
    std::atomic<u32> m_wakes{0};
    task::WaitQueue m_queue{};
};
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_RING_WAITERS_HPP
