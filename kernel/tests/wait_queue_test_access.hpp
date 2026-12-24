/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_WAIT_QUEUE_TEST_ACCESS_HPP
#define OURS_KERNEL_TESTS_WAIT_QUEUE_TEST_ACCESS_HPP 1

#include <ours/task/wait_queue.hpp>

namespace ours::task {
/// Names what WaitQueueBase keeps from a waiter, for the tests.
struct WaitQueueTestAccess {
    /// The two halves of a park, for a test that looks at the transaction between them. The caller
    /// holds |thread|'s PI lock for both, and |queue|'s for the first.
    TA_NO_THREAD_SAFETY_ANALYSIS
    static auto enqueue_locked(WaitQueue &queue, Thread *thread) -> Status {
        return queue.park_thread_preamble_locked(thread, time::Deadline::infinite(),
                                                 ThreadSignals::None, Interruptible::No);
    }

    static auto park(WaitQueue &queue, Thread *thread) -> Status {
        return queue.park_thread_postamble(thread, time::Deadline::infinite());
    }
};
} // namespace ours::task

#endif // #ifndef OURS_KERNEL_TESTS_WAIT_QUEUE_TEST_ACCESS_HPP
