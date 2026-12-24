#include <ours/lockdep.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/time/clock.hpp>

#include <arch/auto_interrupt_disabler.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>

namespace ours::sync {
using task::Scheduler;
using task::Thread;
using Transaction = kconcurrent::ChainLockTransaction;
using ChainGuard = kconcurrent::ChainLockGuard<ChainSpinLock>;

/// Blocks until the event is signalled, or returns at once if it already is. An auto-unsignal event
/// consumes the signal here, so only one waiter is released per signal; a manual-reset one leaves
/// it standing until unsignal().
auto Event::wait_etc(time::Deadline deadline, task::Interruptible interruptible,
                     task::ThreadSignals sigmask) -> Status {
    auto const current_thread = Thread::Current::get();

    // m_result belongs to the wait queue's lock, not the PI lock: signal() and unsignal() write it
    // under the queue lock. That lock is taken under the PI lock, the direction a walk goes, and
    // held from the check through the enqueue, so a signal() either lands before the check and is
    // seen, or after the enqueue and finds this thread to wake
    // (WaitQueue::park_thread_preamble_locked()). It goes before the park; the PI lock is carried
    // into reschedule_common(), for which interrupts and preemption are off.
    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<Status> {
        ChainGuard const pi_guard{current_thread->get_pi_lock().lock()};
        {
            ChainGuard queue_guard{m_wq.get_lock().lock(), ChainGuard::DEFER};
            if (!queue_guard.acquire_or_backoff()) {
                return Transaction::Action::Backoff;
            }
            Transaction::finalize();

            if (m_result.is_some()) {
                auto const result = *m_result;
                if (!!(m_options & Options::AutoUnsignal)) {
                    m_result.reset();
                }
                return result;
            }

            auto const status =
                m_wq.park_thread_preamble_locked(current_thread, deadline, sigmask, interruptible);
            if (Status::Ok != status) {
                return status;
            }
        }

        return m_wq.park_thread_postamble(current_thread, deadline);
    };
    return Transaction::until_done(lockdep::IrqSaveAndPreemptDisable{}, attempt);
}

/// Puts the event back into the unsignalled state, so a later wait() blocks again. Takes the wait
/// queue lock because signal() decides by reading m_result under it, with interrupts off like every
/// holder of a wait queue's lock: a timeout that fires on this CPU wakes its waiter through the
/// same lock and would spin on it for ever under a holder it interrupted.
auto Event::unsignal() -> void {
    Guard<sync::ChainSpinLock, IrqSave> guard{m_wq.get_lock()};
    m_result.reset();
}

/// Signals the event, waking waiters and, unless exactly one waiter consumed it, latching the
/// result so a later wait() returns at once: a manual-reset event always latches, an auto-unsignal
/// event only when there was nobody to hand the signal to (lock_for_notify_one/all answer none()
/// for an empty queue).
auto Event::signal(Status status) -> void {
    // Interrupts off for all of it: the queue lock here, and the PI and run-queue locks
    // Scheduler::unpark_thread() takes below, are spin locks an interrupt on this CPU can want too
    // (the tick takes the run-queue lock), and object::wait_one's observer signals from system call
    // context, which runs with interrupts on. The disabler outlasts the guard's unlock():
    // unpark_thread() runs after the queue lock is dropped and still needs interrupts off.
    arch::AutoInterruptDisabler const irq_disabler;
    Guard<sync::ChainSpinLock, IrqSave> guard{m_wq.get_lock()};

    // Already signalled and not yet consumed: a second signal has nothing to add, and no one can be
    // parked, since wait_etc() returns without parking while the result stands.
    if (m_result.is_some()) {
        return;
    }

    ustl::Option<Thread::UnparkList> unpark_threads;
    if (!!(m_options & Options::AutoUnsignal)) {
        unpark_threads = m_wq.lock_for_notify_one<Thread::UnparkList>(status);
    } else {
        unpark_threads = m_wq.lock_for_notify_all<Thread::UnparkList>(status);
    }

    auto const need_unpark = unpark_threads && !unpark_threads->empty();
    if (!(m_options & Options::AutoUnsignal) || !need_unpark) {
        m_result = status;
    }

    if (need_unpark) {
        guard.unlock();
        Scheduler::unpark_thread(ustl::move(*unpark_threads));
    }
}
} // namespace ours::sync
