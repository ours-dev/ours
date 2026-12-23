/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/lockdep.hpp>
#include <ours/sync/semaphore.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>

#include <arch/auto_interrupt_disabler.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>

namespace ours::sync {
using task::Scheduler;
using task::Thread;
using Transaction = kconcurrent::ChainLockTransaction;
using ChainGuard = kconcurrent::ChainLockGuard<ChainSpinLock>;

/// Every post either wakes one waiter or, if none is queued, adds one to the count: never both,
/// never neither. That keeps "a thread waits only while the count is zero": a unit handed to a
/// waiter never touches the count, and a waiter is never counted. A waiter that times out or is
/// interrupted takes itself off the queue (WaitQueueBase::handle_timeout(),
/// Thread::suspend_or_kill()) under the same queue lock this takes, so a post and a timeout racing
/// for one waiter are ordered by that lock: if the post dequeues it first the waiter returns Ok
/// with the unit; if the timeout does, the post banks the unit for the next wait().
///
/// Safe in IRQ context: every lock here is a spin lock taken with interrupts off, and
/// Scheduler::unpark_thread() only puts the woken thread on a run queue and asks for a reschedule
/// (reschedule_mask() records it as pending on this CPU, or sends an IPI to another); it never
/// switches here. Event::signal() has the same shape; semaphore.test (kernel/commands) posts from a
/// timer handler to a parked waiter.
auto Semaphore::post() -> void {
    m_canary.verify<Self>();

    // Interrupts stay off until the unpark below is done, past the guard's unlock(), for the reason
    // Event::signal() gives.
    arch::AutoInterruptDisabler const irq_disabler;
    Guard<sync::ChainSpinLock, IrqSave> guard{m_wq.get_lock()};

    // Nobody queued: bank the unit for the next wait().
    auto woken = m_wq.lock_for_notify_one<Thread::UnparkList>(Status::Ok);
    if (!woken) {
        m_count += 1;
        return;
    }

    // Committed: the waiter is off the queue with Ok as its status and no timeout can claim it. The
    // wake takes its PI lock, outside the queue lock, so the queue lock goes first.
    guard.unlock();
    Scheduler::unpark_thread(ustl::move(*woken));
}

/// The check and the enqueue happen under one hold of the queue lock, as in Event::wait_etc(): a
/// post that lands before the check is seen by it, and one that lands after finds this thread
/// queued. The PI lock is taken first and held across the park, as Event::wait_etc() does:
/// park_thread_postamble() requires it, interrupts and preemption have to be off by then, and the
/// PI lock is the outer one.
auto Semaphore::wait_etc(time::Deadline const deadline, task::Interruptible const interruptible)
    -> Status {
    m_canary.verify<Self>();

    auto const current_thread = Thread::Current::get();
    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<Status> {
        ChainGuard const pi_guard{current_thread->get_pi_lock().lock()};
        {
            ChainGuard queue_guard{m_wq.get_lock().lock(), ChainGuard::DEFER};
            if (!queue_guard.acquire_or_backoff()) {
                return Transaction::Action::Backoff;
            }
            Transaction::finalize();

            if (m_count > 0) {
                m_count -= 1;
                return Status::Ok;
            }

            // TimeOut here for a deadline already passed, before anything is queued: a wait with a
            // past deadline is a poll.
            auto const status = m_wq.park_thread_preamble_locked(
                current_thread, deadline, task::ThreadSignals::None, interruptible);
            if (Status::Ok != status) {
                return status;
            }
        }

        // Ok means a post() handed this thread its unit, which never went through the count;
        // anything else (TimeOut, a kill, a suspend) means the thread took itself off the queue and
        // got no unit.
        return m_wq.park_thread_postamble(current_thread, deadline);
    };
    return Transaction::until_done(lockdep::IrqSaveAndPreemptDisable{}, attempt);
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
