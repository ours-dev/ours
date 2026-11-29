/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef OURS_LOCKDEP_HPP
#define OURS_LOCKDEP_HPP 1

#include <lockdep/guard.hpp>
#include <lockdep/state_saver.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours {
/// The option tags a Guard takes, re-exported so call sites can write
/// `Guard<SpinLock, IrqSave>` unqualified.
///
/// These were two freshly-declared empty structs, `struct IrqSave {};` and
/// `struct PreemptDisable {};`, unrelated to the lockdep tags of the same
/// name. Since unqualified lookup inside `namespace ours` finds these first,
/// every `Guard<SpinLock, IrqSave>` in the kernel was parameterised on
/// ours::IrqSave -- a type the state-saver machinery has never heard of, and
/// which lockdep::StateSaver cannot map to any saver. Guard also ignored its
/// options entirely at the time, so the mismatch stayed invisible: the guards
/// took their locks and left interrupts enabled, and the debug kernel only
/// gave it away much later by stopping on
/// `DEBUG_ASSERT(arch::irqs_disabled())` inside
/// Scheduler::reschedule_common().
using lockdep::IrqSave;
using lockdep::IrqSaveAndPreemptDisable;
using lockdep::PreemptDisable;

using lockdep::Guard;
using lockdep::ScopedGuard;

/// Scoped shared (reader) guard for reader-writer locks.
/// Registers with the same lockdep class as exclusive `Guard<LockType>` so
/// ordering cycles involving shared or exclusive acquisitions are caught.
template <typename LockType>
class TA_SCOPED_CAPABILITY SharedGuard final {
  public:
    using Lock = LockType;

    explicit SharedGuard(Lock &lock) TA_ACQUIRE_SHARED(lock)
        : m_lock(lock), m_entry(lockdep::DefaultLockClass<Lock>::id()), m_unlocked(false) {
        this->guard();
    }

    ~SharedGuard() TA_RELEASE() {
        unlock();
    }

    TA_RELEASE() auto unlock() -> void {
        if (!m_unlocked) {
            release_lock();
            m_unlocked = true;
        }
    }

    [[nodiscard]]
    auto held() const -> bool {
        return !m_unlocked;
    }

  private:
    USTL_NO_MOVEABLE_AND_COPYABLE(SharedGuard);

    TA_NO_THREAD_SAFETY_ANALYSIS auto guard() -> void {
        if constexpr (lockdep::LOCK_VALIDATION_ENABLED) {
            m_context = lockdep::current_lock_context();
            if (m_context != nullptr) {
                m_context->acquire(m_entry);
            }
        }
        m_lock.acquire_shared();
    }

    TA_NO_THREAD_SAFETY_ANALYSIS auto release_lock() -> void {
        if constexpr (lockdep::LOCK_VALIDATION_ENABLED) {
            if (m_context != nullptr) {
                m_context->release(m_entry);
                m_context = nullptr;
            }
        }
        m_lock.release_shared();
    }

    Lock &m_lock;
    [[no_unique_address]]
    lockdep::AcquiredLockEntry m_entry;
    lockdep::LockContext *m_context = nullptr;
    bool m_unlocked;
};

template <typename LockType>
SharedGuard(LockType &) -> SharedGuard<LockType>;

} // namespace ours

#endif // #ifndef OURS_LOCKDEP_HPP
