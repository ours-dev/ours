/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The threads a test starts, and the one thing that must not go wrong with
// them: a test returns from any line an ASSERT is on, and a thread it leaves
// behind goes on reading its frame.
#ifndef KTEST_THREAD_GROUP_HPP
#define KTEST_THREAD_GROUP_HPP 1

#include <concepts>
#include <source_location>
#include <utility>

#include <ktl/vec.hpp>
#include <ours/chrono.hpp>
#include <ours/status.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/thread.hpp>
#include <ustl/box.hpp>

namespace ktest {

namespace internal {

    /// A ThreadGroup without the type of its stop callback.
    class ThreadGroupBase {
      public:
        using Thread = ours::task::Thread;

        ThreadGroupBase(ThreadGroupBase const &) = delete;
        auto operator=(ThreadGroupBase const &) -> ThreadGroupBase & = delete;

        /// Makes a thread of the group, not started: resume() it once it is set up.
        ///
        /// Returns:
        /// - the thread, which is the group's to join
        /// - null: there is no memory for it
        [[nodiscard]]
        auto spawn(char const *name, Thread::StartRoutine routine, void *arg,
                   ours::task::BaseProfile const &profile) -> Thread *;

        /// As above, with the normal profile of |priority|.
        [[nodiscard]]
        auto spawn(char const *name, Thread::StartRoutine routine, void *arg, usize priority)
            -> Thread *;

        /// Waits for |thread| to end by itself, and takes it out of the group.
        ///
        /// Returns:
        /// - Ok: it ended and is gone, and |retcode|, unless null, holds what it returned
        /// - TimeOut: it did not end within |limit| and is still the group's
        ///
        /// Pre:
        /// - |thread| is of this group and not joined yet
        [[nodiscard]]
        auto join(Thread *thread, i32 *retcode = nullptr, ours::Duration limit = JOIN_LIMIT)
            -> ours::Status;

      protected:
        explicit ThreadGroupBase(std::source_location const location) : m_location(location) {}
        ~ThreadGroupBase() = default;

        /// The stop callback, with its type forgotten.
        struct Stop {
            void *callable;
            void (*invoke)(void *);
        };

        auto finish(Stop stop) -> void;

      private:
        /// How long a thread has to end before that is a failure.
        static constexpr auto JOIN_LIMIT = ours::Duration{ours::Seconds(10)};
        /// How long finish() waits before it calls the stop callback again.
        static constexpr auto STOP_AGAIN_AFTER = ours::Duration{ours::Milliseconds(50)};

        /// What a thread starts with.
        struct Member {
            /// Null once finish() has to start the thread only to end it.
            Thread::StartRoutine routine;
            void *arg;
            Thread *thread;
        };

        static auto run_member(void *arg) -> i32;

        /// Boxed, since a thread keeps a pointer to its own.
        ktl::Vec<ustl::Box<Member>> m_members;
        std::source_location m_location;
    };

    struct NothingToStop final {
        auto operator()() const -> void {}
    };

} // namespace internal

/// The threads of one test, every one of them joined before the group is gone, whichever line the
/// test returns from:
///
///     SpinFlag flag;
///     ktest::ThreadGroup threads{[&] { flag.stop = true; }};
///     auto *const hog = threads.spawn("hog", spin, &flag, task::DEFAULT_PRIORITY);
///     ASSERT_NONNULL(hog);
///     auto _ = hog->resume();
///     ASSERT_TRUE(...);      // returning here stops and joins the hog
///     threads.finish();
///
/// The callback makes every thread end that does not end by itself. It is called before the first
/// join and again until the last, so that one that wakes a queue also reaches a thread that had
/// not parked yet; it must bear being called again.
///
/// Threads that all end by themselves need none: `ktest::ThreadGroup threads;`.
///
/// Declare the group after everything its threads and its callback use.
template <std::invocable OnStop = internal::NothingToStop>
class ThreadGroup final: public internal::ThreadGroupBase {
  public:
    explicit ThreadGroup(OnStop on_stop = {},
                         std::source_location const location = std::source_location::current())
        : ThreadGroupBase(location), m_on_stop(std::move(on_stop)) {}

    ~ThreadGroup() {
        finish();
    }

    /// Tells the threads to end, and joins them all.
    ///
    /// Behavior: a thread never resumed ends without running its routine. Threads that have not
    /// ended after 10 s are a failed check of the test, and are waited for all the same: a hung
    /// run is better than a corrupted one.
    auto finish() -> void {
        ThreadGroupBase::finish(
            {&m_on_stop, [](void *const callable) { (*static_cast<OnStop *>(callable))(); }});
    }

  private:
    OnStop m_on_stop;
};

} // namespace ktest

#endif // #ifndef KTEST_THREAD_GROUP_HPP
