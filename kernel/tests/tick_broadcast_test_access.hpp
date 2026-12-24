/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_TICK_BROADCAST_TEST_ACCESS_HPP
#define OURS_KERNEL_TESTS_TICK_BROADCAST_TEST_ACCESS_HPP 1

#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/time/tick_broadcast.hpp>

#include <ustl/option.hpp>

namespace ours::time {
/// Names what TickBroadcast keeps private. Its one friend among the tests, so it is defined once,
/// here.
struct TickBroadcastTestAccess {
    /// What a group has on record at one moment.
    struct Record {
        /// The deadline of the CPU asked about. INFINITE_TIME if it has none, or if the device has
        /// fired for it and the CPU has not set the next one.
        TimePoint<> deadline;
        /// What the device is armed for, none after a deadline it refused.
        ustl::Option<TimePoint<>> armed_for;
    };

    static auto record_of(TickBroadcast &group, CpuNum const cpu) -> Record {
        Guard<sync::SpinLock, IrqSave> guard(group.m_lock);
        Record record{.deadline = group.m_deadlines[cpu], .armed_for = ustl::NONE};
        if (group.m_armed != TickBroadcast::UNKNOWN_DEADLINE) {
            record.armed_for = group.m_armed;
        }
        return record;
    }
};
} // namespace ours::time

#endif // #ifndef OURS_KERNEL_TESTS_TICK_BROADCAST_TEST_ACCESS_HPP
