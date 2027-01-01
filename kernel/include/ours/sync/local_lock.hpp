/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_LOCAL_LOCK_HPP
#define OURS_SYNC_LOCAL_LOCK_HPP 1

#include <ours/sync/config.hpp>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/interrupt.hpp>
#include <lockdep/lock_policy.hpp>
#include <lockdep/lock_traits.hpp>
#include <lockdep/state_saver.hpp>

namespace ours::sync {
class TA_CAPABILITY("LocalLock") LocalLock {
    using Self = LocalLock;

  public:
    TA_ACQUIRE() auto acquire() -> void;
    TA_RELEASE() auto release() -> void;

  private:
};

struct LocalLockPolicy {
    struct State {};

    using ValidationGuard = ::arch::AutoInterruptDisabler;

    static auto pre_validate(LocalLock &, State &) -> void {}

    TA_ACQUIRE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(LocalLock &lock, State &) -> bool {
        lock.acquire();
        return true;
    }

    TA_RELEASE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto release(LocalLock &lock, State &) -> void {
        lock.release();
    }
};

struct LocalLockIrqSavePolicy {
    struct State {
        ::arch::IrqSavedState irq{};
    };

    using ValidationGuard = lockdep::NullValidationGuard;

    static auto pre_validate(LocalLock &, State &state) -> void {
        state.irq = ::arch::local_irq_save_state();
    }

    TA_ACQUIRE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(LocalLock &lock, State &) -> bool {
        lock.acquire();
        return true;
    }

    TA_RELEASE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto release(LocalLock &lock, State &state) -> void {
        lock.release();
        ::arch::local_irq_restore_state(state.irq);
    }
};

LOCK_DEP_TRAITS(LocalLock, lockdep::ValidationOptions::None)
auto lockdep_policy(LocalLock *, lockdep::OptionTag<lockdep::NoOption> *) -> LocalLockPolicy;
auto lockdep_policy(LocalLock *, lockdep::OptionTag<lockdep::IrqSave> *) -> LocalLockIrqSavePolicy;
} // namespace ours::sync

#endif // #ifndef OURS_SYNC_LOCAL_LOCK_HPP