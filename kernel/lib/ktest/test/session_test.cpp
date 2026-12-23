/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The runner's verdicts, on the host: a Run over services that write its lines
// into a vector and answer for the CPU's state from a variable the test bodies
// change.
#include <ktest/session.hpp>

#include <algorithm>
#include <format>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <hsien/runner.hpp>

namespace {

/// The state the running "CPU" is in; a test body moves it to leave something behind.
ktest::AtomicContext CONTEXT;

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

TEST(KtestSession, ATestThatKeepsASpinLockIsTheOneFailed) {
    ::hsien::TestRecord const records[] = {
        record("Leak.KeepsALock", [](::hsien::Context &) { CONTEXT.spin_locks_held += 1; }),
        // Starts with the lock already held and adds none of its own.
        record("Leak.RunsAfterIt", [](::hsien::Context &) {}),
    };

    EXPECT_EQ(run_all(records), 1);
    EXPECT_TRUE(logged("ktest: FAIL Leak.KeepsALock "));
    EXPECT_TRUE(logged("returned with 1 spin lock(s) held and interrupts on"));
    EXPECT_TRUE(logged("ktest: FAILED Leak.KeepsALock (1 of 1 checks failed)"));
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
    EXPECT_TRUE(logged("ktest: FAILED Leak.LeavesInterruptsOff (1 of 1 checks failed)"));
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

} // namespace
