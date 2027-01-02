/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The stand-in runner's definitions: the shared state the host suite's cases
// reset between themselves, the reporter that captures failures, and the two
// ktest::internal seams the booted runner defines in runner.cpp -- the
// calling thread, and the framework-error channel, which counts instead of
// logging. The active test itself is the shared header's, the same object the
// booted runner publishes.
#include "host_shim.hpp"

#include <ktest/run_stage.hpp>

#include <mutex>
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

namespace {
std::mutex FAILURE_LOCK;
} // namespace

auto NoteFailures::report(hsien::Failure const &failure) -> void {
    // A test's own threads report beside it, as they may to the kernel's log.
    std::scoped_lock const guard{FAILURE_LOCK};
    FAILURES.push_back(std::string{failure.test_name} + ": " + failure.message);
}

std::vector<std::string> FAILURES;
usize FRAMEWORK_ERRORS = 0;
std::vector<std::string> LOG;
NoteFailures REPORTER;

namespace ktest::internal {

auto current_thread() -> void const * {
    thread_local char const THIS_THREAD{};
    return &THIS_THREAD;
}

auto framework_error(char const *what) -> void {
    std::scoped_lock const guard{FAILURE_LOCK};
    FRAMEWORK_ERRORS += 1;
    FAILURES.push_back(std::string{"framework: "} + what);
}

} // namespace ktest::internal

auto run_record(hsien::TestRecord const &record) -> RunOutcome {
    auto const &test = ktest::internal::ACTIVE_TEST;
    ktest::internal::ActiveTest::Publish const published(ktest::internal::ACTIVE_TEST, record.name,
                                                         REPORTER);
    static_cast<void>(record.run(REPORTER));
    return {.failures = test.failed_checks(), .skipped = test.skipped()};
}
