/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Target runner for the shared syscall contract suite, packaged as a component
// in the dev (rel) image and linked against the real vDSO. Prints
// `syscall_contract: passed (<N> checks)` on success or lines containing
// `FAILED` so `./ours test` fails the boot on any divergence.
#include <ours/status.hpp>

#include <array>

#include <contract/syscall_contract.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>

namespace {
auto user_on_fail(void *, std::string_view const test_name, std::string_view const detail) -> void {
    auto _ = ort::debug_line({"syscall_contract: ", test_name, ": ", detail, " FAILED"});
}

auto user_on_status_mismatch(void *, std::string_view const test_name, std::string_view const step,
                             ours::Status const got, ours::Status const expected) -> void {
    auto _ =
        ort::debug_line({"syscall_contract: ", test_name, " [", step, "] = ", ours::to_string(got),
                         " (expected ", ours::to_string(expected), ") FAILED"});
}
} // namespace

auto main(int, char **) -> int {
    auto const reporter = contract::Reporter{
        .ctx = nullptr,
        .on_fail = user_on_fail,
        .on_status_mismatch = user_on_status_mismatch,
    };
    auto const summary = contract::run_all(reporter);
    char digits[10]{};
    if (summary.failed != 0) {
        auto _ = ort::debug_line(
            {"syscall_contract: ", ort::decimal(summary.failed, digits), " case(s) FAILED"});
        return 1;
    }
    auto _ = ort::debug_line(
        {"syscall_contract: passed (", ort::decimal(summary.passed, digits), " cases)"});
    return 0;
}
