/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef INIT_DIRECTORY_USES_HPP
#define INIT_DIRECTORY_USES_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

namespace init {
/// The directory uses the components have between them. Each use the root serves costs it a
/// channel pair, charged to the root for as long as the pair's handles live (<ours/syscall.hpp>,
/// HANDLE_MAX_PER_PROCESS), so what the root can afford is a number of uses for all of its
/// components together: a budget that sized every component for the most one may have (pools.hpp,
/// MAX_DIRECTORY_USES) charged for uses that only one of them had, and ran out of room for new
/// components long before the handles did.
///
/// A component starts at most once and an instance is never destroyed, so a use is taken when the
/// root makes its pair and is never given back; a component that fails to start after taking some
/// keeps them counted, which only errs towards the budget.
///
/// One thread uses it, the root's.
class DirectoryUses final {
  public:
    explicit constexpr DirectoryUses(usize const limit) : m_limit(limit) {}

    /// Takes one use. NoResource, taking nothing, when |limit| have been taken.
    [[nodiscard]]
    constexpr auto take() -> ours::Status {
        if (m_taken == m_limit) {
            return ours::Status::NoResource;
        }
        m_taken += 1;
        return ours::Status::Ok;
    }

    [[nodiscard]]
    constexpr auto taken() const -> usize {
        return m_taken;
    }

    [[nodiscard]]
    constexpr auto limit() const -> usize {
        return m_limit;
    }

  private:
    usize m_limit;
    usize m_taken = 0;
};
} // namespace init

#endif // #ifndef INIT_DIRECTORY_USES_HPP
