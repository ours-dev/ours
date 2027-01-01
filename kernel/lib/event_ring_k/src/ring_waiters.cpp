/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/lockdep.hpp>
#include <ours/task/thread.hpp>

#include <event_ring_k/ring_waiters.hpp>
#include <ustl/option.hpp>

namespace ours::event_ring_k {
using task::Thread;

auto RingWaiters::Waiting::park(time::Deadline const &deadline) const -> Status {
    // Looked at under the queue's lock, where wake_counted() moves it: a wakeup either shows here
    // or finds this thread queued.
    auto const woken = [this]() -> ustl::Option<Status> {
        if (m_waiters.m_wakes.load(std::memory_order_relaxed) != m_wakes_seen) {
            return ustl::some(Status::Ok);
        }
        return ustl::none();
    };
    return m_waiters.m_queue.park_thread(Thread::Current::get(), deadline,
                                         task::ThreadSignals::None, task::Interruptible::Yes,
                                         woken);
}

auto RingWaiters::wake_counted() -> void {
    m_queue.notify_all_with(Status::Ok,
                            [this] { m_wakes.fetch_add(1u, std::memory_order_release); });
}
} // namespace ours::event_ring_k
