/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_WAIT_QUEUE_HPP
#define OURS_TASK_WAIT_QUEUE_HPP 1

#include <ours/task/wait_queue_base.hpp>

#include <ustl/function/function.hpp>
#include <ustl/option.hpp>

namespace ours::task {
/// What a park looks at before it parks, under the queue's lock: the status the wait ends with
/// when there is nothing to wait for, or nothing.
using ParkCheck = ustl::function::Function<auto()->ustl::Option<Status>>;

class WaitQueue final: public WaitQueueBase {
  public:
    WaitQueue() : WaitQueueBase(Type::Plain) {}

    /// Parks the current thread until a wake or the deadline, unless |check| finds nothing to wait
    /// for.
    ///
    /// Behavior: one transaction, which takes the thread's PI lock and then this queue's. |check|
    /// is called once, under both, and the thread is enqueued under the same hold, so a notify
    /// that follows what |check| saw finds the thread queued. An empty |check| parks.
    ///
    /// Returns:
    ///   - what |check| answered, without parking.
    ///   - TimeOut, or the signal's status, when one of them stops the park before it starts.
    ///   - otherwise the status the thread was woken with.
    ///
    /// Pre:
    ///   - the thread holds no chain lock.
    ///   - |check| takes no chain lock and does not block: it runs in the finalized transaction,
    ///     with interrupts and preemption off.
    auto park_thread(Thread *, time::Deadline = time::Deadline::infinite(),
                     ThreadSignals = ThreadSignals::None, Interruptible = Interruptible::Yes,
                     ParkCheck const &check = {}) -> Status;

    auto park_thread_common(Thread *thread, time::Deadline, ThreadSignals) -> Status;

    /// Collects waiters without waking them, so the caller can act while they are committed but not
    /// yet running: Mutex::release_slowpath publishes the new owner between the two, Event::signal
    /// records its result. The queue lock is the caller's: "lock_for" names the phase, not an
    /// acquisition, and Event::signal already holds it when it calls in. Returns nothing for an
    /// empty queue, so a caller can tell "nobody was waiting" from "somebody was".
    template <typename UnparkThreads> // Thread::UnparkList
    TA_REQUIRES(get_lock()) auto lock_for_notify_one(Status) -> ustl::Option<UnparkThreads>;

    template <typename UnparkThreads> // Thread::UnparkList
    TA_REQUIRES(get_lock()) auto lock_for_notify_all(Status) -> ustl::Option<UnparkThreads>;

    auto notify_one(Status) -> void;

    auto notify_all(Status) -> void;

  private:
    /// Removes the head waiter and returns its thread; notify_one/notify_all and the two-phase
    /// lock_for_notify_* pair differ only in what they do after this.
    TA_REQUIRES(get_lock())
    auto dequeue_front_locked(Status status) -> Thread *;

    /// Second half of a wake: resumes a thread this queue has dequeued. Called with the queue lock
    /// dropped, since it takes |thread|'s PI lock itself (the outer lock).
    auto wake_dequeued_thread(Thread *thread, Status status) -> void;
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_WAIT_QUEUE_HPP
