/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Pure record of how a run queue's thread count changed while it was watched.
#ifndef SCHED_CHECKER_COUNT_LOG_HPP
#define SCHED_CHECKER_COUNT_LOG_HPP 1

#include <ours/chrono.hpp>
#include <ours/types.hpp>

#include <span>

#include <ustl/collections/static_vec.hpp>

namespace sched_checker {
/// The bounds of a run queue's thread count since a watch began, and its earliest changes.
class CountLog {
  public:
    /// One change: when it happened, and the count it left.
    struct Entry {
        ours::TimePoint<> at;
        usize count;
    };

    /// The most changes kept.
    static constexpr usize CAPACITY = 64;

    CountLog() = default;

    /// Begins a log of a queue that holds |count| threads.
    explicit CountLog(usize const count) : m_lowest(count), m_highest(count) {}

    CountLog(CountLog const &other) noexcept {
        *this = other;
    }

    auto operator=(CountLog const &other) noexcept -> CountLog & {
        if (this != &other) {
            m_lowest = other.m_lowest;
            m_highest = other.m_highest;
            m_num_dropped = other.m_num_dropped;
            m_entries.clear();
            for (auto const &entry: other.entries()) {
                // Both hold CAPACITY entries, so there is room.
                auto _ = m_entries.push_back(entry);
            }
        }
        return *this;
    }

    ~CountLog() = default;

    /// Takes in a change at |at| that left the queue holding |count| threads.
    ///
    /// Behavior: the bounds take in every change. A full log keeps the entries it has and only
    /// counts this one.
    auto record(ours::TimePoint<> const at, usize const count) -> void {
        if (count < m_lowest) {
            m_lowest = count;
        }
        if (count > m_highest) {
            m_highest = count;
        }
        if (!m_entries.push_back(Entry{at, count})) {
            m_num_dropped += 1;
        }
    }

    /// The fewest threads the queue has held.
    [[nodiscard]]
    auto lowest() const -> usize {
        return m_lowest;
    }

    /// The most threads the queue has held.
    [[nodiscard]]
    auto highest() const -> usize {
        return m_highest;
    }

    /// The changes kept, oldest first.
    [[nodiscard]]
    auto entries() const -> std::span<Entry const> {
        return {m_entries.data(), m_entries.size()};
    }

    /// The number of changes that found the log full.
    [[nodiscard]]
    auto num_dropped() const -> usize {
        return m_num_dropped;
    }

  private:
    usize m_lowest = 0;
    usize m_highest = 0;
    usize m_num_dropped = 0;
    ustl::collections::StaticVec<Entry, CAPACITY> m_entries{};
};
} // namespace sched_checker

#endif // #ifndef SCHED_CHECKER_COUNT_LOG_HPP
