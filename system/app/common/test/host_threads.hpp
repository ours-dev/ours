/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_COMMON_TEST_HOST_THREADS_HPP
#define APP_COMMON_TEST_HOST_THREADS_HPP 1

#include <ours/types.hpp>

#include <functional>

#include <app/parallel.hpp>

/// app::parallel_for() on the host's own threads, so what a program does on several can be tested
/// where ThreadSanitizer sees it.
namespace fake {
struct Threads {
    /// The most one parallel_for() can start; each after that is refused with NoMemory.
    usize room = app::MAX_WORKERS;

    /// Called before each thread is started, on the thread that asked for it.
    std::function<void()> on_start = {};
};

/// The one setting, which a test puts back before it uses it.
auto threads() -> Threads &;
} // namespace fake

#endif // #ifndef APP_COMMON_TEST_HOST_THREADS_HPP
