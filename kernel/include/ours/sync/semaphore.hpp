/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_SEMAPHORE_HPP
#define OURS_SYNC_SEMAPHORE_HPP 1

#include <ours/status.hpp>
#include <ours/task/wait_queue.hpp>
#include <ours/time/timer.hpp>

#include <gktl/canary.hpp>

namespace ours::sync {
/// A counting semaphore: post() hands out one unit, wait() takes one, and a wait blocks while there
/// is none. Unlike an Event's signal(), every post() is kept until a wait() takes it.
///
/// For a producer that cannot take a sleeping lock, such as an interrupt handler queueing a port
/// packet: it tells a consumer "there is one more thing for you" without agreeing on what. The port
/// queues under its own lock, lets it go, then posts; a unit is a claim on one turn at the queue,
/// never on a particular packet.
///
/// m_count (units posted and not yet taken) and m_wq (threads blocked in wait()), both guarded by
/// m_wq's spin lock, keep one invariant: a thread is waiting only while the count is zero. post()
/// hands its unit to the first waiter, or banks it; wait() takes a banked unit, or queues itself.
/// Every post() and wait() takes the queue lock; an atomic fast path is recorded in
/// docs/repairs/261004/kernel-sync.md.
class Semaphore {
    using Self = Semaphore;

  public:
    /// Nothing banked. Not explicit, unlike the one below, so that a struct
    /// holding a semaphore can still be built with `{}`.
    Semaphore() : Semaphore(0) {}

    explicit Semaphore(u64 const initial_count) : m_canary(this), m_wq(), m_count(initial_count) {}

    Semaphore(Self const &) = delete;
    auto operator=(Self const &) -> Self & = delete;

    /// Releases the first waiter, or banks one unit for the next wait(). May be called in IRQ
    /// context: it takes only spin locks, each with interrupts off, and asks for a reschedule
    /// rather than performing one (Scheduler::reschedule_mask()).
    auto post() -> void;

    /// Takes one unit, blocking for as long as there is none. Not
    /// interruptible: a kill or suspend does not end it.
    auto wait() -> Status {
        return wait_etc(time::Deadline::infinite(), task::Interruptible::No);
    }

    /// Takes one unit, blocking until |deadline| at most. Interruptible: a kill or a suspend ends
    /// the wait with the status the sleep returned. TimeOut once the deadline has passed with no
    /// unit taken; a deadline already in the past makes this a poll that never blocks.
    auto wait(time::Deadline const &deadline) -> Status {
        return wait_etc(deadline, task::Interruptible::Yes);
    }

    /// The units banked. For tests and diagnostics only: the answer can be
    /// stale by the time the caller reads it.
    [[nodiscard]]
    auto count() -> u64;

    /// The threads blocked in wait(). For tests and diagnostics only, as
    /// count().
    [[nodiscard]]
    auto num_waiters() -> usize;

  private:
    auto wait_etc(time::Deadline deadline, task::Interruptible interruptible) -> Status;

    gktl::Canary m_canary;
    task::WaitQueue m_wq;
    u64 m_count TA_GUARDED(m_wq.get_lock());
};
} // namespace ours::sync

#endif // #ifndef OURS_SYNC_SEMAPHORE_HPP
