/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_MUTEX_TEST_ACCESS_HPP
#define OURS_KERNEL_TESTS_MUTEX_TEST_ACCESS_HPP 1

#include <ours/sync/mutex.hpp>
#include <ours/task/owned_wait_queue.hpp>

#include <atomic>

namespace ours::sync {
/// Names what Mutex keeps private. Its one friend among the tests, so it is defined once, here.
struct MutexTestAccess {
    static auto give_ways() -> u64 {
        return Mutex::give_ways();
    }

    static auto queue(Mutex &mutex) -> task::OwnedWaitQueue & {
        return mutex.m_waiters;
    }

    /// The CPU a contender takes the holder to be on, INVALID_CPU_NUM if nobody has said.
    static auto holder_cpu(Mutex const &mutex) -> CpuNum {
        return mutex.m_cpunum.load(std::memory_order_relaxed);
    }

    /// Whether a woken waiter has claimed the next release.
    static auto claimed(Mutex const &mutex) -> bool {
        return !!(mutex.m_state.load(std::memory_order_acquire) & Mutex::State::Handoff);
    }
};
} // namespace ours::sync

#endif // #ifndef OURS_KERNEL_TESTS_MUTEX_TEST_ACCESS_HPP
