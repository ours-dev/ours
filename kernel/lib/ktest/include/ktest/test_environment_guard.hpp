/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KTEST_TEST_ENVIRONMENT_GUARD_HPP
#define KTEST_TEST_ENVIRONMENT_GUARD_HPP 1

#include <array>

#include <ours/cpu_mask.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <sched_balance/steal_budget.hpp>

namespace ktest {

/// What a test may change and every later one would run under, put back as it was when this is
/// destroyed: the calling thread's CPU affinities and base profile, and the scheduler's knobs. The
/// runner holds one around each test, so a test may pin itself and return from any line.
///
/// Destroying it may move the thread to another CPU, so it needs a context that can be switched.
class TestEnvironmentGuard final {
  public:
    TestEnvironmentGuard();
    TestEnvironmentGuard(TestEnvironmentGuard const &) = delete;
    auto operator=(TestEnvironmentGuard const &) -> TestEnvironmentGuard & = delete;
    ~TestEnvironmentGuard();

  private:
    ours::CpuMask m_hard_affinity;
    ours::CpuMask m_soft_affinity;
    ours::task::BaseProfile m_base_profile;
    std::array<usize, sched_balance::NUM_KNOBS> m_knobs{};
};

} // namespace ktest

#endif // #ifndef KTEST_TEST_ENVIRONMENT_GUARD_HPP
