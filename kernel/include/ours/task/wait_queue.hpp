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

/// What a notify does under the queue's lock before it takes the waiters off, or nothing.
using NotifyStep = ustl::function::Function<auto()->void>;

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

    /// Asserts that a thread may be woken here: a caller that holds a spin lock holds preemption
    /// off too.
    ///
    /// Behavior: for code that wakes a thread only on some calls, so that every call checks its
    /// caller, and not the rare one alone that finds somebody waiting.
    static auto assert_may_notify() -> void;

    /// Wakes the waiter the scheduler would run first, if there is one, with |status|.
    ///
    /// Behavior: as notify_all_with(), for one waiter.
    auto notify_one_with(Status status, NotifyStep const &step) -> void;

    /// Wakes every waiter, each with |status|.
    ///
    /// Behavior: |step| runs first, under the queue's lock, which the waiters are taken off under
    /// too: what it reads or writes changes together with who waits. All of them are made ready
    /// before any of them can run on this CPU, and a CPU that has to reschedule is asked once. One
    /// that outranks the caller runs before this returns, unless the caller holds preemption off or
    /// is in an interrupt handler. The queue is not touched once the first waiter is made ready, so
    /// its owner may be one of them and free it.
    ///
    /// Pre:
    ///   - |step| does not block or wake a thread.
    ///   - A caller that holds a spin lock holds preemption off too, or it would be switched away
    ///     from with the lock.
    auto notify_all_with(Status status, NotifyStep const &step) -> void;

    auto notify_one(Status const status) -> void {
        notify_one_with(status, {});
    }

    auto notify_all(Status const status) -> void {
        notify_all_with(status, {});
    }

  private:
    auto notify_up_to(usize max_wake, Status status, NotifyStep const &step) -> void;

    /// Takes the head waiter off the queue and returns its thread.
    TA_REQUIRES(get_lock())
    auto dequeue_front_locked(Status status) -> Thread *;
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_WAIT_QUEUE_HPP
