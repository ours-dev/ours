/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_LOCAL_LOCK_HPP
#define OURS_SYNC_LOCAL_LOCK_HPP 1

#include <ours/sync/basic_lock_policy.hpp>
#include <ours/sync/config.hpp>

#include <lockdep/lock_traits.hpp>

namespace ours::sync {
class TA_CAPABILITY("LocalLock") LocalLock {
    using Self = LocalLock;

  public:
    TA_ACQUIRE() auto acquire() -> void;
    TA_RELEASE() auto release() -> void;

  private:
};

LOCK_DEP_TRAITS(LocalLock, lockdep::ValidationOptions::None)
auto lockdep_policy(LocalLock *, lockdep::OptionTag<lockdep::NoOption> *)
    -> BasicLockPolicy<LocalLock, lockdep::NoOption>;
auto lockdep_policy(LocalLock *, lockdep::OptionTag<lockdep::IrqSave> *)
    -> BasicLockPolicy<LocalLock, lockdep::IrqSave>;
} // namespace ours::sync

#endif // #ifndef OURS_SYNC_LOCAL_LOCK_HPP