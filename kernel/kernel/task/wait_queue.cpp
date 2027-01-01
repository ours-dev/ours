#include <ours/lockdep.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>

#include <kconcurrent/chain_lock_transaction.hpp>
#include <ustl/limits.hpp>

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

auto WaitQueue::dequeue_front_locked(Status status) -> Thread * {
    auto &waiter = *m_waiters.begin();

    [[maybe_unused]]
    auto const dequeued = dequeue_waiter_locked(waiter, status);
    DEBUG_ASSERT(dequeued);
    return Thread::of(&waiter);
}

auto WaitQueue::assert_may_notify() -> void {
    DEBUG_ASSERT(sync::SpinLock::num_held_cpu() == 0 ||
                     Thread::Current::preemption_state().is_held_off_by_scope(),
                 "a thread is woken under a spin lock with preemption on");
}

/// Two halves. Under the queue's lock the waiters are committed: off the queue, with their status,
/// so that no timeout can still claim one. They are woken with the lock dropped, because a wake
/// takes the thread's PI lock, which is the outer of the two.
auto WaitQueue::notify_up_to(usize const max_wake, Status const status, NotifyStep const &step)
    -> void {
    verify_type(Type::Plain);
    assert_may_notify();

    // From before the lock to after the last wake: the thread keeps the CPU while it has waiters
    // that are neither queued nor ready.
    AutoEagerReschedDisabler const until_all_are_ready;
    Thread::UnparkList woken;
    {
        Guard<sync::ChainSpinLock, IrqSave> const guard{get_lock()};
        if (step) {
            step();
        }
        for (usize i = 0; i < max_wake && !is_empty(); ++i) {
            woken.push_back(*dequeue_front_locked(status));
        }
    }
    Scheduler::unpark_thread(ustl::move(woken));
}

auto WaitQueue::notify_one_with(Status const status, NotifyStep const &step) -> void {
    notify_up_to(1, status, step);
}

auto WaitQueue::notify_all_with(Status const status, NotifyStep const &step) -> void {
    notify_up_to(ustl::NumericLimits<usize>::max(), status, step);
}
} // namespace ours::task
