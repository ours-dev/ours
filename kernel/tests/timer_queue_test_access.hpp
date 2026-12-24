/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_TIMER_QUEUE_TEST_ACCESS_HPP
#define OURS_KERNEL_TESTS_TIMER_QUEUE_TEST_ACCESS_HPP 1

#include <ours/cpu.hpp>
#include <ours/time/timer_queue.hpp>

namespace ours::time {
/// Names what TimerQueue keeps private. Its one friend among the tests, so it is defined once, here.
struct TimerQueueTestAccess {
    /// When the slice of the thread that runs on |cpu| ends, INFINITE_TIME if none is set there.
    static auto preemption_deadline(CpuNum const cpu) -> TimePoint<> {
        auto &queue = TimerQueue::get(cpu);
        Guard<sync::SpinLock, IrqSave> guard(queue.m_lock);
        return queue.m_preemption_deadline;
    }
};
} // namespace ours::time

#endif // #ifndef OURS_KERNEL_TESTS_TIMER_QUEUE_TEST_ACCESS_HPP
