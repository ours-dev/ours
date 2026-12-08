/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef OURS_LOCKDEP_HPP
#define OURS_LOCKDEP_HPP 1

#include <lockdep/guard.hpp>
#include <lockdep/lock_class.hpp>
#include <lockdep/lock_policy.hpp>
#include <lockdep/state_saver.hpp>
#include <lockdep/thread_lock_state.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours {
/// Re-export lockdep's guard vocabulary and option tags into `namespace ours`
/// so kernel call sites can write `Guard<SpinLock, IrqSave>`, `ScopedGuard`,
/// `Lock<Mutex>`, and `LockOrder` unqualified without defining shadow tags.
using lockdep::ADOPT_LOCK;
using lockdep::AdoptLock;
using lockdep::assert_no_locks_held;
using lockdep::Guard;
using lockdep::IRQ_SAVE;
using lockdep::IRQ_SAVE_AND_PREEMPT_DISABLE;
using lockdep::IrqSave;
using lockdep::IrqSaveAndPreemptDisable;
using lockdep::Lock;
using lockdep::lock_class;
using lockdep::LockOrder;
using lockdep::NullGuard;
using lockdep::PREEMPT_DISABLE;
using lockdep::PreemptDisable;
using lockdep::ScopedGuard;

/// Scoped shared (reader) guard for reader-writer locks.
///
/// Records shared acquisitions under the same lockdep class as exclusive
/// `Guard<LockType>` so ordering cycles involving reader or writer locks are
/// checked uniformly.
template <typename LockType>
class TA_SCOPED_CAPABILITY SharedGuard final {
    using Policy = lockdep::PolicyFor<LockType, lockdep::NoOption>;

  public:
    explicit SharedGuard(::lockdep::Lock<LockType> &lock) TA_ACQUIRE_SHARED(lock)
        : m_lock(&lock.lock()), m_entry(&lock.lock(), lock.id()) {
        this->guard();
    }

    /// Transitional bare-lock constructor; removed alongside `Guard(LockType &)`
    /// once kernel `RwLock` declarations wrap `lockdep::Lock<sync::RwLock>`.
    explicit SharedGuard(LockType &lock) TA_ACQUIRE_SHARED(lock)
        : m_lock(&lock), m_entry(&lock, lockdep::DefaultLockClass<LockType>::id()) {
        this->guard();
    }

    ~SharedGuard() TA_RELEASE() {
        unlock();
    }

    TA_RELEASE() auto unlock() -> void {
        if (m_lock != nullptr) {
            release_lock();
            m_lock = nullptr;
        }
    }

    [[nodiscard]]
    auto held() const -> bool {
        return m_lock != nullptr;
    }

    [[nodiscard]]
    explicit operator bool() const {
        return m_lock != nullptr;
    }

  private:
    USTL_NO_MOVEABLE_AND_COPYABLE(SharedGuard);

    TA_NO_THREAD_SAFETY_ANALYSIS auto guard() -> void {
        if constexpr (lockdep::LOCK_VALIDATION_ENABLED) {
            typename Policy::ValidationGuard const validation_guard{};
            m_context.set(lockdep::system_get_thread_lock_state(lockdep::options_of(m_entry.id())));
            if (auto *const state = m_context.get()) {
                state->acquire(m_entry);
            }
        }
        m_lock->acquire_shared();
    }

    TA_NO_THREAD_SAFETY_ANALYSIS auto release_lock() -> void {
        if constexpr (lockdep::LOCK_VALIDATION_ENABLED) {
            if (auto *const state = m_context.get()) {
                typename Policy::ValidationGuard const validation_guard{};
                state->release(m_entry);
                m_context.set(nullptr);
            }
        }
        m_lock->release_shared();
    }

    LockType *m_lock{nullptr};

    [[no_unique_address]]
    lockdep::priv::GuardEntry m_entry;

    [[no_unique_address]]
    lockdep::priv::ContextHolder<lockdep::LOCK_VALIDATION_ENABLED> m_context;
};

template <typename LockType>
SharedGuard(::lockdep::Lock<LockType> &) -> SharedGuard<LockType>;

template <typename LockType>
SharedGuard(LockType &) -> SharedGuard<LockType>;

} // namespace ours

#endif // #ifndef OURS_LOCKDEP_HPP
