/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/lockdep.hpp>
#include <ours/sync/semaphore.hpp>
#include <ours/task/thread.hpp>

namespace ours::sync {
using task::Thread;

/// Every post either wakes one waiter or, if none is queued, adds one to the count: never both,
/// never neither. That keeps "a thread waits only while the count is zero": a unit handed to a
/// waiter never touches the count, and a waiter is never counted. A waiter that times out or is
/// interrupted takes itself off the queue (WaitQueueBase::handle_timeout(),
/// Thread::suspend_or_kill()) under the same queue lock this takes, so a post and a timeout racing
/// for one waiter are ordered by that lock: if the post dequeues it first the waiter returns Ok
/// with the unit; if the timeout does, the post banks the unit for the next wait().
///
/// Safe in IRQ context: every lock here is a spin lock taken with interrupts off, and the woken
/// thread runs once the handler is done.
auto Semaphore::post() -> void {
    m_canary.verify<Self>();

    m_wq.notify_one_with(Status::Ok, [this]() TA_REQUIRES(m_wq.get_lock()) -> void {
        if (m_wq.is_empty()) {
            m_count += 1;
        }
    });
}

/// The park looks at the count under the queue's lock, the one it enqueues under: a post that lands
/// before the look is seen by it, and one that lands after finds this thread queued.
auto Semaphore::wait_etc(time::Deadline const deadline, task::Interruptible const interruptible)
    -> Status {
    m_canary.verify<Self>();

    auto const take = [this]() TA_REQUIRES(m_wq.get_lock()) -> ustl::Option<Status> {
        if (m_count == 0) {
            return ustl::none();
        }
        m_count -= 1;
        return ustl::some(Status::Ok);
    };
    // Ok from a wake means a post() handed this thread its unit, which never went through the
    // count; anything else (TimeOut, a kill, a suspend) means the thread took itself off the queue
    // and got no unit.
    return m_wq.park_thread(Thread::Current::get(), deadline, task::ThreadSignals::None,
                            interruptible, take);
}

auto Semaphore::count() -> u64 {
    Guard<sync::ChainSpinLock, IrqSave> guard{m_wq.get_lock()};
    return m_count;
}

auto Semaphore::num_waiters() -> usize {
    Guard<sync::ChainSpinLock, IrqSave> guard{m_wq.get_lock()};
    return m_wq.size();
}
} // namespace ours::sync
