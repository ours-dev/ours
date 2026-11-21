/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The global stage around a whole `ktest` run. An environment is what every
// test shares but no fixture should have to rebuild: SetUp runs once before
// the run's first test and TearDown once after its last, however the run went.
// Kept free of kernel headers so the host tests exercise the same walk.
#ifndef KTEST_ENVIRONMENT_HPP
#define KTEST_ENVIRONMENT_HPP 1

#include <hsien/environment.hpp>
#include <hsien/test.hpp>

namespace ktest {

/// One global stage. The class and its registry are hsien's; ktest adds the
/// walk that frames each stage the way the runner frames a hook, which is
/// what lets an assertion inside SetUp record against the run. A test file
/// registers one at namespace scope, whose initializer runs with the kernel's
/// other boot-time constructors and stores one pointer.
using Environment = ::hsien::Environment;

/// Registers |environment| in the image's registry for the next and every
/// later run, in registration order. False when the registry is full, which
/// the runner reports as a framework error instead of silently running
/// without the environment.
[[nodiscard]]
auto add_environment(Environment &environment) -> bool;

namespace internal {

    /// One run's environments: the SetUps it ran and how far it got, so the
    /// TearDowns unwind exactly the prefix that was set up, in reverse. The
    /// runner holds one per run over the image's registry and calls
    /// set_up() before its tests and tear_down() after them; the host tests
    /// drive the same two calls over a registry of their own.
    class EnvironmentRun {
      public:
        explicit EnvironmentRun(::hsien::EnvironmentRegistry const &registry)
            : m_registry(&registry) {}

        /// SetUp on each registered environment, in registration order,
        /// stopping at the first that recorded a failure. True when every
        /// registered environment was set up.
        [[nodiscard]]
        auto set_up(hsien::Reporter &reporter) -> bool;

        /// TearDown in reverse over the environments whose SetUp ran,
        /// including the one that failed -- which is what makes TearDown the
        /// place to undo a half-finished SetUp. A failed TearDown is
        /// reported and the unwind goes on: it has nothing left to undo.
        auto tear_down(hsien::Reporter &reporter) -> void;

      private:
        ::hsien::EnvironmentRegistry const *m_registry;
        usize m_attempted{};
    };

} // namespace internal

} // namespace ktest

#endif // #ifndef KTEST_ENVIRONMENT_HPP
