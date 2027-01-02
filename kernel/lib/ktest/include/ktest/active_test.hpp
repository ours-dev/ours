/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The test a runner is executing, as the assertions see it. There is one
// ActiveTest per image, in static storage: a run executes one test or stage at
// a time (Run::Entry keeps runs exclusive), so one slot is enough, and the
// assertion macros reach it without a parameter, which keeps a test body in
// the plain `void()` shape.
//
// A failed check may come from any thread and any CPU, since a test's threads
// check what only they can see. So everything such a check touches is atomic
// and in static storage: a thread that checks while its test is ending, or
// after, finds no dead frame, only a test that has changed or none at all.
#ifndef KTEST_ACTIVE_TEST_HPP
#define KTEST_ACTIVE_TEST_HPP 1

#include <algorithm>
#include <array>
#include <atomic>
#include <source_location>
#include <string_view>

#include <gktl/types.hpp>
#include <hsien/test.hpp>

namespace ktest::internal {

/// Longest skip reason the active test keeps. The runner prints it after the
/// test body has returned, so the reason is copied rather than pointed at; a
/// longer one is truncated.
inline constexpr usize SKIP_REASON_ROOM = 96;

/// The calling thread's identity, compared against the published owner.
[[nodiscard]]
auto current_thread() -> void const *;

/// Reports a misuse of the framework, such as an assertion with no test
/// running. The kernel logs it at error level, so a run that hits one fails
/// even though no test recorded a failed check.
auto framework_error(char const *what) -> void;

class ActiveTest final {
    using SkipReason = std::array<char, SKIP_REASON_ROOM>;

  public:
    constexpr ActiveTest() noexcept = default;
    ActiveTest(ActiveTest const &) = delete;
    auto operator=(ActiveTest const &) -> ActiveTest & = delete;
    ActiveTest(ActiveTest &&) = delete;
    auto operator=(ActiveTest &&) -> ActiveTest & = delete;
    ~ActiveTest() = default;

    /// Publishes a test with nothing recorded, on the calling thread and for
    /// the scope's lifetime; its results are read before the scope ends. The
    /// test published before it, if any, comes back with its own results,
    /// which is how a test checks that another fails.
    ///
    /// |name| and |reporter| must outlive every thread that may still check:
    /// both are static in the kernel.
    class Publish final {
      public:
        Publish(ActiveTest &test, char const *const name, ::hsien::Reporter &reporter)
            : m_test(&test)
            , m_outer_name(test.m_name.load(std::memory_order_relaxed))
            , m_outer_reporter(test.m_reporter.load(std::memory_order_relaxed))
            , m_outer_owner(test.m_owner.load(std::memory_order_relaxed))
            , m_outer_failed_checks(test.failed_checks())
            , m_outer_skipped(test.m_skipped)
            , m_outer_skip_reason(test.m_skip_reason) {
            test.set(name, &reporter, current_thread(), 0, false, {});
        }
        ~Publish() {
            m_test->set(m_outer_name, m_outer_reporter, m_outer_owner, m_outer_failed_checks,
                        m_outer_skipped, m_outer_skip_reason);
        }
        Publish(Publish const &) = delete;
        auto operator=(Publish const &) -> Publish & = delete;
        Publish(Publish &&) = delete;
        auto operator=(Publish &&) -> Publish & = delete;

      private:
        ActiveTest *m_test;
        char const *m_outer_name;
        ::hsien::Reporter *m_outer_reporter;
        void const *m_outer_owner;
        usize m_outer_failed_checks;
        bool m_outer_skipped;
        SkipReason m_outer_skip_reason;
    };

    /// Records one failed check, from any thread.
    ///
    /// Behavior: every assertion path ends here.
    auto record_failure(std::source_location const location, std::string_view const message)
        -> void {
        auto const *const name = m_name.load(std::memory_order_acquire);
        if (name == nullptr) {
            framework_error("an assertion ran with no test running");
            return;
        }
        auto *const reporter = m_reporter.load(std::memory_order_acquire);
        if (reporter == nullptr) {
            framework_error("an assertion ran with no test running");
            return;
        }
        m_failed_checks.fetch_add(1, std::memory_order_relaxed);
        reporter->report({.test_name = name, .location = location, .message = message.data()});
    }

    /// Marks the test skipped.
    ///
    /// Behavior: only the test's own thread may, since the others have no say in whether the
    /// machine can exercise it; from another it is a framework error.
    auto skip(std::string_view const reason) -> void {
        if (m_name.load(std::memory_order_acquire) == nullptr) {
            framework_error("KTEST_SKIP ran with no test running");
            return;
        }
        if (m_owner.load(std::memory_order_relaxed) != current_thread()) {
            framework_error("KTEST_SKIP ran on a thread that is not running the test");
            return;
        }
        m_skip_reason = {};
        std::ranges::copy(reason.substr(0, m_skip_reason.size() - 1), m_skip_reason.begin());
        m_skipped = true;
    }

    /// How many checks failed so far, the threads' included.
    ///
    /// Behavior: final once the test's threads have been joined.
    [[nodiscard]]
    auto failed_checks() const -> usize {
        return m_failed_checks.load(std::memory_order_relaxed);
    }

    /// For the test's own thread, as is skip_reason().
    [[nodiscard]]
    auto skipped() const -> bool {
        return m_skipped;
    }

    [[nodiscard]]
    auto skip_reason() const -> char const * {
        return m_skip_reason.data();
    }

  private:
    auto set(char const *const name, ::hsien::Reporter *const reporter, void const *const owner,
             usize const failed_checks, bool const skipped, SkipReason const &skip_reason) -> void {
        if (name == nullptr) {
            // Unpublish the name first so concurrent checkers stop seeing an active test before
            // the reporter pointer is cleared.
            m_name.store(nullptr, std::memory_order_release);
            m_owner.store(owner, std::memory_order_relaxed);
            m_failed_checks.store(failed_checks, std::memory_order_relaxed);
            m_skipped = skipped;
            m_skip_reason = skip_reason;
            m_reporter.store(reporter, std::memory_order_release);
            return;
        }
        m_reporter.store(reporter, std::memory_order_release);
        m_owner.store(owner, std::memory_order_relaxed);
        m_failed_checks.store(failed_checks, std::memory_order_relaxed);
        m_skipped = skipped;
        m_skip_reason = skip_reason;
        // Last, so that a thread that finds the name finds its reporter and owner.
        m_name.store(name, std::memory_order_release);
    }

    /// The published test's name; null when none is published.
    std::atomic<char const *> m_name{nullptr};
    std::atomic<::hsien::Reporter *> m_reporter{nullptr};
    std::atomic<usize> m_failed_checks{0};

    /// The thread the published test runs on. Compared and never followed.
    std::atomic<void const *> m_owner{nullptr};
    bool m_skipped{};
    SkipReason m_skip_reason{};
};

/// The image's one active test.
inline constinit ActiveTest ACTIVE_TEST;

} // namespace ktest::internal

#endif // #ifndef KTEST_ACTIVE_TEST_HPP
