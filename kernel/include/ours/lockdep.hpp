/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef OURS_LOCKDEP_HPP
#define OURS_LOCKDEP_HPP 1

#include <lockdep/guard.hpp>
#include <lockdep/lock_class.hpp>
#include <lockdep/lock_policy.hpp>
#include <lockdep/state_saver.hpp>
#include <lockdep/thread_lock_state.hpp>

namespace ours {
/// Re-export lockdep's guard vocabulary and option tags into `namespace ours`
/// so kernel call sites can write `Guard guard{lock, IrqSave}`, `ScopedGuard`,
/// `Lock<Mutex>`, and `LockOrder` unqualified without defining shadow tags.
using lockdep::ADOPT_LOCK;
using lockdep::AdoptLock;
using lockdep::assert_no_locks_held;
using lockdep::Guard;
using lockdep::IrqSave;
using lockdep::IrqSaveAndPreemptDisable;
using lockdep::Lock;
using lockdep::lock_class;
using lockdep::LockOrder;
using lockdep::NullGuard;
using lockdep::PreemptDisable;
using lockdep::ScopedGuard;

/// Scoped shared (reader) guard for reader-writer locks; recorded under the same lockdep class as
/// the exclusive `Guard<LockType>`, so ordering cycles through reader or writer locks are checked
/// uniformly.
template <typename LockType>
class [[nodiscard("name the guard so the lock stays held for the scope")]] TA_SCOPED_CAPABILITY
    SharedGuard final {
    using Policy = lockdep::PolicyFor<LockType, lockdep::NoOption>;

  public:
    explicit SharedGuard(::lockdep::Lock<LockType> &lock) TA_ACQUIRE_SHARED(lock)
        : m_lock(&lock.lock()), m_entry(&lock.lock(), lock.id()) {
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
    SharedGuard(SharedGuard const &) = delete ("one guard releases the lock once");
    auto operator=(SharedGuard const &)
        -> SharedGuard & = delete ("one guard releases the lock once");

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

} // namespace ours

#endif // #ifndef OURS_LOCKDEP_HPP
