/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The stand-in runner's definitions: the shared state the host suite's cases
// reset between themselves, the reporter that captures failures, and the two
// ktest::internal seams the booted runner defines in runner.cpp -- the
// calling thread, a fixed token here because the host runs one thread, and
// the framework-error channel, which counts instead of logging. The active
// test itself is the shared header's, the same object the booted runner
// publishes.
#include "host_shim.hpp"

#include <ktest/run_stage.hpp>

#include <string_view>

#include <cstdlib>

// The assertion the gktl primitives carry (parse_u64's base check) ends in
// ours::vpanic, which the kernel defines and the host suite stands in with
// an abort -- the misuse paths it guards never run in a passing suite.
namespace ours {
auto vpanic(std::string_view) -> void {
    std::abort();
}
} // namespace ours

auto NoteFailures::report(hsien::Failure const &failure) -> void {
    FAILURES.push_back(std::string{failure.test_name} + ": " + failure.message);
}

std::vector<std::string> FAILURES;
usize FRAMEWORK_ERRORS = 0;
std::vector<std::string> LOG;
NoteFailures REPORTER;

namespace ktest::internal {

auto current_thread() -> void const * {
    // One thread: any fixed address names it.
    static char const THE_THREAD{};
    return &THE_THREAD;
}

auto framework_error(char const *what) -> void {
    FRAMEWORK_ERRORS += 1;
    FAILURES.push_back(std::string{"framework: "} + what);
}

} // namespace ktest::internal

auto run_record(hsien::TestRecord const &record) -> RunOutcome {
    {
        ktest::internal::ActiveTest::Publish const published(ktest::internal::ACTIVE_TEST);
        static_cast<void>(record.run(REPORTER));
    }
    auto outcome = RunOutcome{};
    outcome.failures = ktest::internal::ACTIVE_TEST.checks();
    outcome.skipped = ktest::internal::ACTIVE_TEST.skipped();
    return outcome;
}
