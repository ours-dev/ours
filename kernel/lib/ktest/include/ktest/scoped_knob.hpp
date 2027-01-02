/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KTEST_SCOPED_KNOB_HPP
#define KTEST_SCOPED_KNOB_HPP 1

#include <ours/task/steal_policy.hpp>

namespace ktest {

/// A knob of the scheduler at a value of the test's, for as long as this lives. The runner puts
/// every knob back after a test; this is for a test that wants one back sooner.
class [[nodiscard("name the ScopedKnob so the value is restored at scope exit")]] ScopedKnob final {
  public:
    ScopedKnob(ours::task::Knob const knob, usize const value)
        : m_knob(knob)
        , m_before(ours::task::StealPolicy::get(knob))
        , m_took(ours::task::StealPolicy::set(knob, value)) {}
    ScopedKnob(ScopedKnob const &) = delete;
    auto operator=(ScopedKnob const &) -> ScopedKnob & = delete;
    ~ScopedKnob() {
        // The knob held this value, so it is in its range.
        auto _ = ours::task::StealPolicy::set(m_knob, m_before);
    }

    /// Whether the knob took the value.
    [[nodiscard]]
    auto took() const -> bool {
        return m_took;
    }

  private:
    ours::task::Knob m_knob;
    usize m_before;
    bool m_took;
};

} // namespace ktest

#endif // #ifndef KTEST_SCOPED_KNOB_HPP
