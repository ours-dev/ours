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

/// Runs one hook -- a suite's or an environment's SetUp or TearDown -- the way
/// a test runs, minus the test: a published active test and a context the
/// hook's assertions record into, no RUN or OK line, and nothing added to the
/// summary. True when nothing in the hook failed.
template <typename Step>
auto run_hook(char const *const name, Step &&step, ::hsien::Reporter &reporter) -> bool {
    ActiveTest::Publish const published(ACTIVE_TEST);
    auto context = ::hsien::Context{name, reporter};
    BindScope const scope(context);
    step(context);
    return context.failure_count() == 0;
}

} // namespace ktest::internal

#endif // #ifndef KTEST_RUN_STAGE_HPP
