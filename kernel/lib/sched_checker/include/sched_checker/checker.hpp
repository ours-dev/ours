/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// The periodic check for a CPU that stays idle while a thread waits on another.
#ifndef SCHED_CHECKER_CHECKER_HPP
#define SCHED_CHECKER_CHECKER_HPP 1

#include <ours/cpu.hpp>
#include <ours/task/count_log.hpp>
#include <ours/task/thread.hpp>
#include <ours/types.hpp>

#include <sched_checker/judge.hpp>
#include <ustl/option.hpp>

namespace sched_checker {
enum class State : u32 {
    Off,
    /// Until the next look.
    Waiting,
    /// Inside the window of the suspects of one look.
    Watching,
};

/// Counts since boot. Every suspect ends in one of the last four, or is still being watched.
struct Counters {
    u64 looks;
    u64 suspects;
    u64 dismissed;
    u64 missed;
    u64 allowed_by_policy;
    /// Suspects whose window turn_off() cut short.
    u64 abandoned;
};

/// A suspect that was not dismissed.
struct Finding {
    ours::CpuNum idle;
    ours::CpuNum victim;
    Verdict verdict;
    /// The crowded CPU's thread count at the judgement, the running one included.
    usize num_runnable;
    /// The thread that waited.
    ours::task::Thread::Name waiter;
    ours::task::CountLog idle_log;
    ours::task::CountLog victim_log;
};

/// The checker at one moment.
struct Status {
    State state;
    Counters counters;
    /// The latest finding since boot.
    ustl::Option<Finding> last;
};

/// Starts looking, the first look one period after the call.
///
/// Behavior: does nothing when it is on already.
///
/// Pre:
///   - The caller may block.
auto turn_on() -> void;

/// Stops looking.
///
/// Behavior: does nothing when it is off already.
///
/// Pre:
///   - The caller may block.
///
/// Post:
///   - No CPU is watched, and no look or judgement runs.
auto turn_off() -> void;

[[nodiscard]]
auto status() -> Status;
} // namespace sched_checker

#endif // #ifndef SCHED_CHECKER_CHECKER_HPP
