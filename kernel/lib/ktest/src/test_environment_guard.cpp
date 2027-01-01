/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ktest/test_environment_guard.hpp>

#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>

namespace ktest {

using ours::task::Knob;
using ours::task::StealPolicy;
using ours::task::Thread;

namespace {

    /// The calling thread's own state, which only it or a test's thread changes.
    auto own_state() -> ours::task::SchedulerState const & {
        Thread const &self = *Thread::Current::get();
        return self.scheduler_state();
    }

} // namespace

TestEnvironmentGuard::TestEnvironmentGuard()
    : m_hard_affinity(own_state().cpu_affinity().hard_mask())
    , m_soft_affinity(own_state().cpu_affinity().soft_mask())
    , m_base_profile(own_state().base_profile()) {
    for (auto i = usize{0}; i < m_knobs.size(); ++i) {
        m_knobs[i] = StealPolicy::get(static_cast<Knob>(i));
    }
}

TestEnvironmentGuard::~TestEnvironmentGuard() {
    for (auto i = usize{0}; i < m_knobs.size(); ++i) {
        // The knob held this value, so it is in its range.
        auto _ = StealPolicy::set(static_cast<Knob>(i), m_knobs[i]);
    }

    auto &self = *Thread::Current::get();
    if (own_state().base_profile() != m_base_profile) {
        self.override_base_profile(m_base_profile);
    }
    if (own_state().cpu_affinity().soft_mask() != m_soft_affinity) {
        self.set_cpu_affinity_soft(m_soft_affinity);
    }
    if (own_state().cpu_affinity().hard_mask() != m_hard_affinity) {
        self.set_cpu_affinity_hard(m_hard_affinity);
    }
}

} // namespace ktest
