#include <ours/lockdep.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

namespace ours::sync {
using task::Thread;

/// Blocks until the event is signalled, or returns at once if it already is. An auto-unsignal event
/// consumes the signal here, so only one waiter is released per signal; a manual-reset one leaves
/// it standing until unsignal().
auto Event::wait_etc(time::Deadline deadline, task::Interruptible interruptible,
                     task::ThreadSignals sigmask) -> Status {
    // m_result belongs to the wait queue's lock: signal() and unsignal() write it under that lock,
    // and the park looks at it under the same hold that enqueues, so a signal() either lands
    // before the look and is seen, or finds this thread queued.
    auto const consume = [this]() TA_REQUIRES(m_wq.get_lock()) -> ustl::Option<Status> {
        auto const result = m_result;
        if (result.is_some() && !!(m_options & Options::AutoUnsignal)) {
            m_result.reset();
        }
        return result;
    };
    return m_wq.park_thread(Thread::Current::get(), deadline, sigmask, interruptible, consume);
}

/// Puts the event back into the unsignalled state, so a later wait() blocks again. Takes the wait
/// queue lock because signal() decides by reading m_result under it, with interrupts off like every
/// holder of a wait queue's lock: a timeout that fires on this CPU wakes its waiter through the
/// same lock and would spin on it for ever under a holder it interrupted.
auto Event::unsignal() -> void {
    Guard<sync::ChainSpinLock, IrqSave> guard{m_wq.get_lock()};
    m_result.reset();
}

/// Latches the result, so that a later wait() returns at once, unless one waiter consumes it: an
/// auto-unsignal event with somebody in its queue hands the signal over.
auto Event::signal(Status status) -> void {
    auto const latch = [this, status]() TA_REQUIRES(m_wq.get_lock()) -> void {
        // A second signal has nothing to add to one that stands, and wakes nobody: wait_etc() does
        // not park while the result is there.
        if (m_result.is_some()) {
            return;
        }
        if (!(m_options & Options::AutoUnsignal) || m_wq.is_empty()) {
            m_result = status;
        }
    };
    if (!!(m_options & Options::AutoUnsignal)) {
        m_wq.notify_one_with(status, latch);
    } else {
        m_wq.notify_all_with(status, latch);
    }
}
} // namespace ours::sync
