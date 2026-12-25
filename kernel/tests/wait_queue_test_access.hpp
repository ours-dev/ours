/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_WAIT_QUEUE_TEST_ACCESS_HPP
#define OURS_KERNEL_TESTS_WAIT_QUEUE_TEST_ACCESS_HPP 1

#include <ours/task/wait_queue.hpp>

namespace ours::task {
/// Names what WaitQueueBase keeps from a waiter, for the tests.
struct WaitQueueTestAccess {
    /// The first half of a park that keeps its lock: queues |thread| on |queue|.
    ///
    /// Returns:
    ///   - as WaitQueueBase::park_thread_preamble_locked().
    ///
    /// Pre:
    ///   - the caller holds |thread|'s PI lock and |queue|'s.
    TA_NO_THREAD_SAFETY_ANALYSIS
    static auto enqueue_locked(WaitQueue &queue, Thread *thread) -> Status {
        return queue.park_thread_preamble_locked(thread, time::Deadline::infinite(),
                                                 ThreadSignals::None, Interruptible::No);
    }

    static auto park_locked(WaitQueue &queue, Thread *thread) -> Status {
        return queue.park_thread_postamble(thread, time::Deadline::infinite());
    }

    /// The park that holds nothing while it waits.
    ///
    /// Returns:
    ///   - as WaitQueueBase::park().
    template <typename Attempt>
    static auto park(Thread *current, time::Deadline deadline, Attempt &&attempt) -> Status {
        return WaitQueueBase::park(current, deadline, static_cast<Attempt &&>(attempt));
    }

    /// The second half of that park by itself, for a test that keeps the CPU between the halves.
    ///
    /// Returns:
    ///   - as WaitQueueBase::park_queued().
    static auto park_queued(Thread *current, time::Deadline deadline) -> Status {
        return WaitQueueBase::park_queued(current, deadline);
    }
};
} // namespace ours::task

#endif // #ifndef OURS_KERNEL_TESTS_WAIT_QUEUE_TEST_ACCESS_HPP
