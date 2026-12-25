/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_TIMER_QUEUE_TEST_ACCESS_HPP
#define OURS_KERNEL_TESTS_TIMER_QUEUE_TEST_ACCESS_HPP 1

#include <ours/cpu.hpp>
#include <ours/time/timer_queue.hpp>

#include <ustl/option.hpp>

namespace ours::time {
/// Names what TimerQueue keeps private. Its one friend among the tests, so it is defined once, here.
struct TimerQueueTestAccess {
    /// When the slice of the thread that runs on |cpu| ends, INFINITE_TIME if none is set there.
    static auto preemption_deadline(CpuNum const cpu) -> TimePoint<> {
        auto &queue = TimerQueue::get(cpu);
        Guard<sync::SpinLock, IrqSave> guard(queue.m_lock);
        return queue.m_preemption_deadline;
    }

    /// What a queue has on record at one moment.
    struct Arming {
        /// What the device is armed for, none after a deadline it refused.
        ustl::Option<TimePoint<>> armed_for;
        /// No timer runs sooner than this.
        TimePoint<> held_off_until;
    };

    static auto arming_of(CpuNum const cpu) -> Arming {
        auto &queue = TimerQueue::get(cpu);
        Guard<sync::SpinLock, IrqSave> guard(queue.m_lock);
        Arming arming{.armed_for = ustl::NONE, .held_off_until = queue.m_hold_off_until};
        if (queue.m_armed_deadline != TimerQueue::UNKNOWN_DEADLINE) {
            arming.armed_for = queue.m_armed_deadline;
        }
        return arming;
    }
};
} // namespace ours::time

#endif // #ifndef OURS_KERNEL_TESTS_TIMER_QUEUE_TEST_ACCESS_HPP
