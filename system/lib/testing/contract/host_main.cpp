/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Host runner for the shared syscall contract suite, linked against
// //system/lib/testing/fake_kernel. Verifies fake_kernel obeys the exact
// behavioral rules that syscall_contract verifies against the real kernel.
#include <string>

#include <contract/syscall_contract.hpp>
#include <fake_kernel.hpp>
#include <gtest/gtest.h>

namespace {
auto gtest_on_fail(void *, std::string_view const test_name, std::string_view const detail)
    -> void {
    ADD_FAILURE() << test_name << ": " << detail;
}

auto gtest_on_status_mismatch(void *, std::string_view const test_name, std::string_view const step,
                              ours::Status const got, ours::Status const expected) -> void {
    ADD_FAILURE() << test_name << " [" << step << "]: got " << ours::to_string(got) << ", expected "
                  << ours::to_string(expected);
}

TEST(SyscallContract, FakeKernelMatchesRealKernelContract) {
    fake::kernel().reset();
    auto const reporter = contract::Reporter{
        .ctx = nullptr,
        .on_fail = gtest_on_fail,
        .on_status_mismatch = gtest_on_status_mismatch,
    };
    auto const summary = contract::run_all(reporter);
    EXPECT_EQ(summary.failed, 0u);
    EXPECT_GT(summary.passed, 0u);
}
} // namespace
