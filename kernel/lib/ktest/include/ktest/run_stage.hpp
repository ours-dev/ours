/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The stage runner: what runs a suite hook or an environment stage the way a
// test runs, minus the test. One shared definition for the runner and the
// environment walk, header-inline so the kernel image and the host suite
// compile it against the same active test — which is what
// lets a hook's or a stage's assertions find the framing that published for
// them, on either side.
#ifndef KTEST_RUN_STAGE_HPP
#define KTEST_RUN_STAGE_HPP 1

#include <ktest/active_test.hpp>

namespace ktest::internal {

/// Runs one hook -- a suite's or an environment's SetUp or TearDown -- as a test of its own.
///
/// Behavior: the hook's assertions record into an active test published for it. It prints no RUN
/// or OK line and adds nothing to the summary.
///
/// Returns:
/// - true: nothing in the hook failed
template <typename Step>
auto run_hook(char const *const name, Step &&step, ::hsien::Reporter &reporter) -> bool {
    ActiveTest::Publish const published(ACTIVE_TEST, name, reporter);
    auto context = ::hsien::Context{name, reporter};
    step(context);
    return ACTIVE_TEST.failed_checks() == 0;
}

} // namespace ktest::internal

#endif // #ifndef KTEST_RUN_STAGE_HPP
