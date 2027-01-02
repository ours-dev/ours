/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The runner's verdicts, on the host: a Run over services that write its lines
// into a vector and answer for the machine's state from variables the test
// bodies change. gtest.h takes the bare assertion names over from ktest's, which
// is expected: the cases are gtest's.
#include <ktest/assertions.hpp>
#include <ktest/session.hpp>

#include <algorithm>
#include <atomic>
#include <format>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmacro-redefined"
#include <gtest/gtest.h>
#pragma clang diagnostic pop

#include <hsien/runner.hpp>

namespace {

/// The state the running "CPU" is in; a test body moves it to leave something behind.
ktest::AtomicContext CONTEXT;

/// What a test may change of its machine, and a run puts back.
int ENVIRONMENT = 0;

/// Every line the run logged, info and error alike.
std::vector<std::string> LINES;

struct FakeServices {
    template <typename... Args>
    auto info(std::string_view const format, Args const &...args) const -> void {
        LINES.push_back(std::vformat(format, std::make_format_args(args...)));
    }

    template <typename... Args>
    auto error(std::string_view const format, Args const &...args) const -> void {
        info(format, args...);
    }

    [[nodiscard]]
    auto now() const -> int {
        return 0;
    }

    [[nodiscard]]
    auto microseconds_since(int const) const -> u64 {
        return 0;
    }

    [[nodiscard]]
    auto atomic_context() const -> ktest::AtomicContext {
        return CONTEXT;
    }

    [[nodiscard]]
    auto preserve_environment() const -> auto {
        class Preserved final {
          public:
            Preserved() = default;
            Preserved(Preserved const &) = delete;
            auto operator=(Preserved const &) -> Preserved & = delete;
            ~Preserved() {
                ENVIRONMENT = m_before;
            }

          private:
            int m_before = ENVIRONMENT;
        };
        return Preserved{};
    }
};

/// The run is as large as the kernel's, so it stays off the stack.
ktest::Run<FakeServices> RUN{FakeServices{}};

auto record(char const *const name, void (*const invoke)(::hsien::Context &))
    -> ::hsien::TestRecord {
    return {.name = name, .invoke = invoke, .location = std::source_location::current()};
}

/// Runs |records| from a clean state and answers the command's exit status.
auto run_all(std::span<::hsien::TestRecord const> const records) -> int {
    CONTEXT = {};
    LINES.clear();
    auto const tests = ::hsien::TestRegistry{records.data(), records.data() + records.size()};
    return RUN.execute(tests, nullptr, nullptr, "*");
}

auto logged(std::string_view const part) -> bool {
    return std::ranges::any_of(
        LINES, [part](std::string const &line) { return line.find(part) != std::string::npos; });
}

// NOLINTBEGIN(modernize-use-trailing-return-type): TEST expands to a definition without a trailing return type.
TEST(KtestSession, ATestThatKeepsASpinLockIsTheOneFailed) {
    ::hsien::TestRecord const records[] = {
        record("Leak.KeepsALock", [](::hsien::Context &) { CONTEXT.spin_locks_held += 1; }),
        // Starts with the lock already held and adds none of its own.
        record("Leak.RunsAfterIt", [](::hsien::Context &) {}),
    };

    EXPECT_EQ(run_all(records), 1);
    EXPECT_TRUE(logged("ktest: FAIL Leak.KeepsALock "));
    EXPECT_TRUE(logged("returned with 1 spin lock(s) held and interrupts on"));
    EXPECT_TRUE(logged("ktest: FAILED Leak.KeepsALock (failed checks: 1)"));
    EXPECT_TRUE(logged("ktest: OK Leak.RunsAfterIt"));
    EXPECT_TRUE(logged("ktest: SUMMARY ran=2 passed=1 failed=1 skipped=0"));
}

TEST(KtestSession, ATestThatLeavesInterruptsOffIsFailed) {
    ::hsien::TestRecord const records[] = {
        record("Leak.LeavesInterruptsOff",
               [](::hsien::Context &) { CONTEXT.irqs_disabled = true; }),
    };

    EXPECT_EQ(run_all(records), 1);
    EXPECT_TRUE(logged("returned with 0 spin lock(s) held and interrupts off"));
    EXPECT_TRUE(logged("ktest: FAILED Leak.LeavesInterruptsOff (failed checks: 1)"));
}

TEST(KtestSession, ATestThatPutsEverythingBackPasses) {
    ::hsien::TestRecord const records[] = {
        record("Leak.PutsItBack",
               [](::hsien::Context &) {
                   CONTEXT.spin_locks_held += 1;
                   CONTEXT.spin_locks_held -= 1;
               }),
    };

    EXPECT_EQ(run_all(records), 0);
    EXPECT_TRUE(logged("ktest: OK Leak.PutsItBack"));
    EXPECT_FALSE(logged("ktest: FAIL"));
}

TEST(KtestSession, EachTestStartsInTheEnvironmentTheRunStartedIn) {
    static std::vector<int> FOUND;
    ::hsien::TestRecord const records[] = {
        record("Environment.ChangesIt",
               [](::hsien::Context &context) {
                   FOUND.push_back(ENVIRONMENT);
                   ENVIRONMENT = 7;
                   context.check(false);
               }),
        record("Environment.RunsAfterIt", [](::hsien::Context &) { FOUND.push_back(ENVIRONMENT); }),
    };

    FOUND.clear();
    EXPECT_EQ(run_all(records), 1);
    EXPECT_EQ(FOUND, (std::vector{0, 0}));
    EXPECT_TRUE(logged("ktest: SUMMARY ran=2 passed=1 failed=1 skipped=0"));
}

TEST(KtestSession, AFailedCheckOfAWorkerFailsTheTestAndTheRun) {
    ::hsien::TestRecord const records[] = {
        record("Worker.Fails",
               [](::hsien::Context &) {
                   std::thread{[] { KTEST_RECORD_MESSAGE("seen by the worker"); }}.join();
               }),
        record("Worker.RunsAfterIt", [](::hsien::Context &) {}),
    };

    EXPECT_EQ(run_all(records), 1);
    EXPECT_TRUE(logged("ktest: FAIL Worker.Fails "));
    EXPECT_TRUE(logged("seen by the worker"));
    EXPECT_TRUE(logged("ktest: FAILED Worker.Fails (failed checks: 1)"));
    EXPECT_TRUE(logged("ktest: OK Worker.RunsAfterIt"));
}

/// Keeps what it is told, for the test that runs another inside itself.
class Overheard final: public ::hsien::Reporter {
  public:
    auto report(::hsien::Failure const &failure) -> void override {
        names.emplace_back(failure.test_name);
    }
    std::vector<std::string> names;
};

TEST(KtestSession, ATestPublishedInsideAnotherLeavesItsResultsAlone) {
    auto &test = ktest::internal::ACTIVE_TEST;
    Overheard outer_reporter;
    Overheard inner_reporter;
    ktest::internal::ActiveTest::Publish const outer(test, "Outer", outer_reporter);
    KTEST_RECORD_MESSAGE("the outer test's");
    {
        ktest::internal::ActiveTest::Publish const inner(test, "Inner", inner_reporter);
        EXPECT_EQ(test.failed_checks(), usize{0});
        KTEST_RECORD_MESSAGE("the inner test's");
        KTEST_RECORD_MESSAGE("and another");
        test.skip("the inner test's");
        EXPECT_EQ(test.failed_checks(), usize{2});
    }
    EXPECT_EQ(test.failed_checks(), usize{1});
    EXPECT_FALSE(test.skipped());
    EXPECT_EQ(outer_reporter.names, std::vector<std::string>{"Outer"});
    EXPECT_EQ(inner_reporter.names, (std::vector<std::string>{"Inner", "Inner"}));
}

/// Thread-safe reporter used to stress publish/unpublish races against concurrent workers.
class AtomicReporter final: public ::hsien::Reporter {
  public:
    auto report(::hsien::Failure const &) -> void override {
        reported.fetch_add(1, std::memory_order_relaxed);
    }
    std::atomic<usize> reported{0};
};

TEST(KtestSession, ConcurrentUnpublishNeverDereferencesNullReporter) {
    static AtomicReporter RACING_REPORTER;
    RACING_REPORTER.reported.store(0, std::memory_order_relaxed);

    auto &test = ktest::internal::ACTIVE_TEST;
    std::atomic<bool> stop{false};
    std::thread worker{[&] {
        while (!stop.load(std::memory_order_acquire)) {
            test.record_failure(std::source_location::current(), "racing failure");
            test.skip("racing skip from worker");
        }
    }};

    for (auto i = 0; i < 2000; ++i) {
        ktest::internal::ActiveTest::Publish const published(test, "RacingTest", RACING_REPORTER);
    }

    stop.store(true, std::memory_order_release);
    worker.join();
}

TEST(KtestSession, EntryIsMutuallyExclusiveAcrossThreads) {
    static ktest::Run<FakeServices> CONCURRENT_RUN{FakeServices{}};
    std::atomic<int> inside{0};
    std::atomic<bool> overlap{false};
    std::atomic<int> entered_count{0};

    std::vector<std::thread> threads;
    threads.reserve(4);
    for (auto t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (auto i = 0; i < 1000; ++i) {
                ktest::Run<FakeServices>::Entry const entry{CONCURRENT_RUN};
                if (entry.entered()) {
                    entered_count.fetch_add(1, std::memory_order_relaxed);
                    if (inside.fetch_add(1, std::memory_order_acq_rel) != 0) {
                        overlap.store(true, std::memory_order_release);
                    }
                    inside.fetch_sub(1, std::memory_order_acq_rel);
                }
            }
        });
    }
    for (auto &thread: threads) {
        thread.join();
    }
    EXPECT_FALSE(overlap.load(std::memory_order_acquire));
    EXPECT_GT(entered_count.load(std::memory_order_relaxed), 0);
}
// NOLINTEND(modernize-use-trailing-return-type)

} // namespace
