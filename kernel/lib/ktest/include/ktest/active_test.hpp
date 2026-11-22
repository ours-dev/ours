/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The test a runner is executing, as the assertions see it. There is one
// ActiveTest per image, in static storage: a run executes one test or stage at
// a time (Run::Entry keeps runs exclusive, and no hook nests inside a test), so
// one slot is enough, and the assertion macros reach it without a parameter,
// which keeps a test body in the plain `void()` shape.
//
// Which thread owns the published test is the one field another thread may
// read: an assertion from a worker thread is rejected after reading it and
// touches nothing else. Every other field is written and read only by the
// owning thread, so it needs no atomic.
#ifndef KTEST_ACTIVE_TEST_HPP
#define KTEST_ACTIVE_TEST_HPP 1

#include <atomic>
#include <source_location>
#include <string_view>

#include <hsien/test.hpp>

namespace ktest::internal {

/// Longest skip reason the active test keeps. The runner prints it after the
/// test body has returned, so the reason is copied rather than pointed at; a
/// longer one is truncated.
inline constexpr usize SKIP_REASON_ROOM = 96;

/// The calling thread's identity, compared against the published owner. The
/// kernel answers with its current thread (runner.cpp); the host, which runs
/// one thread, answers with a fixed token (test/host_shim.cpp).
[[nodiscard]]
auto current_thread() -> void const *;

/// Reports a misuse of the framework, such as an assertion with no test
/// running. The kernel logs it at error level, so a run that hits one fails
/// even though no test recorded a failed check.
auto framework_error(char const *what) -> void;

class ActiveTest final {
  public:
    constexpr ActiveTest() noexcept = default;
    ActiveTest(ActiveTest const &) = delete;
    auto operator=(ActiveTest const &) -> ActiveTest & = delete;
    ActiveTest(ActiveTest &&) = delete;
    auto operator=(ActiveTest &&) -> ActiveTest & = delete;
    ~ActiveTest() = default;

    /// Publishes a fresh test on the calling thread for the scope's lifetime.
    /// Publishing and the owner are one store, so "a test is published" and
    /// "its thread is known" cannot disagree. The results stay readable after
    /// the scope ends, until the next publish.
    class Publish final {
      public:
        explicit Publish(ActiveTest &test) : m_test(&test) {
            m_test->begin();
        }
        ~Publish() {
            m_test->end();
        }
        Publish(Publish const &) = delete;
        auto operator=(Publish const &) -> Publish & = delete;
        Publish(Publish &&) = delete;
        auto operator=(Publish &&) -> Publish & = delete;

      private:
        ActiveTest *m_test;
    };

    /// Binds the runtime's Context, where failed checks are counted and
    /// reported, for the lifetime of one test body. The generated adapters
    /// call these through BindScope.
    auto bind(::hsien::Context &context) -> void {
        if (m_owner.load(std::memory_order_relaxed) == nullptr) {
            framework_error("a test body ran with no test published");
            return;
        }
        m_context = &context;
    }

    auto unbind() -> void {
        m_context = nullptr;
    }

    /// Records one failed check. Every assertion path ends here. The owner is
    /// checked before any other field is touched: a worker thread that lands
    /// here must be told off, not let near the runner's state.
    auto record_failure(std::source_location const location, std::string_view const message)
        -> void {
        if (!owned_by_caller("an assertion ran with no test running",
                             "an assertion ran on a thread that is not running the test")) {
            return;
        }
        if (m_context == nullptr) {
            framework_error("an assertion ran before the test context was bound");
            return;
        }
        ++m_checks;
        m_context->check(false, location, message.data());
    }

    /// Marks the test skipped. The reason is copied, so a temporary string is
    /// fine; a longer one is truncated.
    auto skip(char const *const reason) -> void {
        if (!owned_by_caller("KTEST_SKIP ran with no test running",
                             "KTEST_SKIP ran on a thread that is not running the test")) {
            return;
        }
        auto const text = std::string_view{reason};
        auto const room = sizeof(m_skip_reason) - 1;
        auto const count = text.size() < room ? text.size() : room;
        for (auto i = usize{0}; i < count; ++i) {
            m_skip_reason[i] = text[i];
        }
        m_skip_reason[count] = '\0';
        m_skipped = true;
    }

    /// The results, read by the owning thread while the test is published
    /// (a fixture asking whether SetUp skipped) or by the runner after it.
    [[nodiscard]]
    auto checks() const -> usize {
        return m_checks;
    }

    [[nodiscard]]
    auto skipped() const -> bool {
        return m_skipped;
    }

    [[nodiscard]]
    auto skip_reason() const -> char const * {
        return m_skip_reason;
    }

  private:
    auto begin() -> void {
        m_context = nullptr;
        m_checks = 0;
        m_skipped = false;
        m_skip_reason[0] = '\0';
        // Last, so the owner never names a test whose fields are still the
        // previous one's. Relaxed: the fields are only read on this thread.
        m_owner.store(current_thread(), std::memory_order_relaxed);
    }

    auto end() -> void {
        m_owner.store(nullptr, std::memory_order_relaxed);
    }

    /// Whether a test is published and the caller is the thread it runs on.
    /// Each misuse has its own console line, which the caller names.
    auto owned_by_caller(char const *const no_test, char const *const wrong_thread) const -> bool {
        auto const *const owner = m_owner.load(std::memory_order_relaxed);
        if (owner == nullptr) {
            framework_error(no_test);
            return false;
        }
        if (owner != current_thread()) {
            framework_error(wrong_thread);
            return false;
        }
        return true;
    }

    /// The thread the published test runs on; null when none is published.
    /// Atomic because a worker thread that asserts by mistake reads it, and
    /// the read that is there to diagnose the mistake must not race the store.
    std::atomic<void const *> m_owner{nullptr};
    ::hsien::Context *m_context{nullptr};
    usize m_checks{};
    bool m_skipped{};
    char m_skip_reason[SKIP_REASON_ROOM]{};
};

/// The image's one active test.
inline constinit ActiveTest ACTIVE_TEST;

/// Binds the Context to the active test for the lifetime of one test body.
/// The generated adapter holds one of these around the body it calls.
class BindScope final {
  public:
    explicit BindScope(::hsien::Context &context) {
        ACTIVE_TEST.bind(context);
    }
    ~BindScope() {
        ACTIVE_TEST.unbind();
    }
    BindScope(BindScope const &) = delete;
    auto operator=(BindScope const &) -> BindScope & = delete;
    BindScope(BindScope &&) = delete;
    auto operator=(BindScope &&) -> BindScope & = delete;
};

} // namespace ktest::internal

#endif // #ifndef KTEST_ACTIVE_TEST_HPP
