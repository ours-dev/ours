#include <ours/lockdep.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>

#include <kconcurrent/chain_lock_transaction.hpp>

namespace ours::task {

TA_NO_THREAD_SAFETY_ANALYSIS
auto WaitQueue::park_thread(Thread *thread, time::Deadline deadline, ThreadSignals sigmask,
                            Interruptible interruptible, ParkCheck const &check) -> Status {
    verify_type(Type::Plain);

    using Transaction = kconcurrent::ChainLockTransaction;
    using sync::ChainGuard;

    auto const attempt =
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<ustl::Option<Status>> {
        ChainGuard const pi_guard{thread->get_pi_lock().lock()};
        ChainGuard queue_guard{get_lock().lock(), ChainGuard::DEFER};
        if (!queue_guard.acquire_or_backoff()) {
            return Transaction::Action::Backoff;
        }
        Transaction::finalize();

        if (check) {
            if (auto const answer = check(); answer.is_some()) {
                return ustl::some(*answer);
            }
        }

        // TimeOut here for a deadline already passed, before anything is queued: a wait
        // with a past deadline is a poll.
        auto const status = park_thread_preamble_locked(thread, deadline, sigmask, interruptible);
        if (Status::Ok != status) {
            return ustl::some(status);
        }
        return ustl::none();
    };
    return park(thread, deadline, attempt);
}

auto WaitQueue::notify_one(Status status) -> void {
    verify_type(Type::Plain);

    Thread *thread = nullptr;
    {
        Guard<sync::ChainSpinLock, IrqSave> guard{get_lock()};
        if (is_empty()) {
            return;
        }

        thread = dequeue_front_locked(status);
    }

    // Dequeued under the lock above, so no timeout can still be holding a
    // claim on it; the wake itself runs with the queue lock dropped.
    wake_dequeued_thread(thread, status);
}

auto WaitQueue::notify_all(Status status) -> void {
    verify_type(Type::Plain);

    for (;;) {
        Thread *thread = nullptr;
        {
            Guard<sync::ChainSpinLock, IrqSave> guard{get_lock()};
            if (is_empty()) {
                return;
            }

            thread = dequeue_front_locked(status);
        }

        wake_dequeued_thread(thread, status);
    }
}

/// Takes waiters off the queue without waking them, so the caller can act in between: the two-phase
/// form of notify_one()/notify_all(), for when something has to happen while the waiters are
/// committed but not yet running (Mutex::release_slowpath publishes the new owner into m_state
/// between the two, Event::signal records the result before dropping its guard). The caller already
/// holds m_lock: "lock_for" names the phase, not an acquisition, and taking it here would deadlock
/// on the non-recursive SpinLock. Nothing is returned when the queue is empty, so the caller can
/// tell "nobody was waiting" from "somebody was".
template <typename UnparkThreads>
auto WaitQueue::lock_for_notify_one(Status status) -> ustl::Option<UnparkThreads> {
    verify_type(Type::Plain);
    get_lock().assert_held();

    if (is_empty()) {
        return ustl::none();
    }

    // begin() is the earliest virtual deadline: the waiter the scheduler would have run first.
    UnparkThreads threads;
    threads.push_back(*dequeue_front_locked(status));
    return ustl::some(ustl::move(threads));
}

template <typename UnparkThreads>
auto WaitQueue::lock_for_notify_all(Status status) -> ustl::Option<UnparkThreads> {
    verify_type(Type::Plain);
    get_lock().assert_held();

    if (is_empty()) {
        return ustl::none();
    }

    UnparkThreads threads;
    while (!is_empty()) {
        threads.push_back(*dequeue_front_locked(status));
    }
    return ustl::some(ustl::move(threads));
}

template auto WaitQueue::lock_for_notify_one(Status) -> ustl::Option<Thread::UnparkList>;
template auto WaitQueue::lock_for_notify_all(Status) -> ustl::Option<Thread::UnparkList>;

} // namespace ours::task
