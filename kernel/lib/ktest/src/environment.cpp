/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The environment walk. hsien keeps the registry; this file frames each stage
// through the shared stage runner, which publishes the run state an assertion
// inside SetUp or TearDown records into, so no caller passes machinery in.
#include <ktest/environment.hpp>
#include <ktest/run_stage.hpp>

namespace ktest {

auto add_environment(Environment &environment) -> bool {
    return ::hsien::EnvironmentRegistry::image().add(environment);
}

namespace internal {

    auto EnvironmentRun::set_up(hsien::Reporter &reporter) -> bool {
        auto const entries = m_registry->entries();
        m_attempted = 0;
        while (m_attempted < entries.size()) {
            auto &environment = *entries[m_attempted];
            auto const ok = run_hook(
                "ktest.EnvironmentSetUp", [&](::hsien::Context &) { environment.SetUp(); },
                reporter);
            m_attempted += 1;
            if (!ok) {
                return false;
            }
        }
        return true;
    }

    auto EnvironmentRun::tear_down(hsien::Reporter &reporter) -> void {
        auto const entries = m_registry->entries();
        while (m_attempted > 0) {
            m_attempted -= 1;
            auto &environment = *entries[m_attempted];
            auto const ok = run_hook(
                "ktest.EnvironmentTearDown", [&](::hsien::Context &) { environment.TearDown(); },
                reporter);
            if (!ok) {
                // This one error line is what tells the console the stage
                // did not come down clean.
                framework_error("the environment teardown failed");
            }
        }
    }

} // namespace internal

} // namespace ktest
