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

/// Removes the head waiter and returns its thread. The queue lock is already
/// held; the four callers differ only in what they do afterwards.
auto WaitQueue::dequeue_front_locked(Status status) -> Thread * {
    auto &waiter = *m_waiters.begin();

    [[maybe_unused]]
    auto const dequeued = dequeue_waiter_locked(waiter, status);
    DEBUG_ASSERT(dequeued);
    return Thread::of(&waiter);
}

auto WaitQueue::wake_dequeued_thread(Thread *thread, Status status) -> void {
    // The waker takes the woken thread's PI lock: unsleep() ends in
    // Scheduler::unpark_thread(), which requires it (it changes the thread's
    // state and queues it, reading its scheduling context, which that lock
    // guards). Until this Guard
    // existed the wake ran with no lock on |thread| at all, racing a
    // suspend_or_kill() that reads state() under the same lock.
    //
    // Lock order: PI lock outside, queue lock inside -- the queue lock was
    // dropped by the caller before it got here, so nothing is inverted.
    // Preemption is disabled as well as interrupts, as every other holder of
    // a PI lock around the unpark does (Thread::resume()): the thread being
    // woken must not preempt us while we still hold its lock.
    Guard<sync::ChainSpinLock, IrqSaveAndPreemptDisable> guard{thread->get_pi_lock()};
    wake_dequeued_thread_locked(thread, status);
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
