/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_RCU_HPP
#define OURS_SYNC_RCU_HPP 1

#include <ours/assert.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>

#include <atomic>

namespace ours::sync {
namespace detail {
    struct CpuRcu;

    auto rcu_read_enter() -> CpuRcu *;
    auto rcu_read_exit(CpuRcu *slot) -> void;
} // namespace detail

/// Read-copy-update (RCU) for lockless, read-mostly kernel state: a reader
/// runs without taking the writer's lock and without disabling hardware
/// interrupts, and a writer reclaims an unlinked object only after
/// rcu_synchronize() confirms every reader that could have observed it has
/// left its read section.
///
/// Each CPU tracks its read-side nesting depth and entry epoch in a single
/// per-CPU atomic word. A thread-context reader disables preemption so it
/// stays on its CPU for the guard's life and cannot sleep; hardware interrupts
/// remain enabled. Hard-IRQ handlers use the exact same RcuReadGuard and nest
/// reentrantly on the same per-CPU slot. NMI handlers must not use RCU.
///
/// A read section must stay short and non-blocking: no sleeping, no Mutex or
/// RwLock, no CanBlock allocation, and no user-memory copy.

/// Marks one RCU read-side critical section on the current CPU.
///
/// Behavior: disables preemption in thread context (skipped at early boot
/// before the first thread exists) and increments the local CPU's read-side
/// nesting counter. Hardware interrupts are not disabled. Nests arbitrarily
/// and is legal from hard-IRQ context or inside a spin lock.
class [[nodiscard]] RcuReadGuard final {
  public:
    RcuReadGuard() : m_preempt(task::AutoPreemptDisabler::Defer) {
        if (task::Thread::Current::get() != nullptr) {
            m_preempt.disable();
        }
        m_slot = detail::rcu_read_enter();
    }

    RcuReadGuard(RcuReadGuard const &) = delete ("one guard is one read");
    auto operator=(RcuReadGuard const &) -> RcuReadGuard & = delete ("one guard is one read");
    RcuReadGuard(RcuReadGuard &&) = delete ("one guard is one read");
    auto operator=(RcuReadGuard &&) -> RcuReadGuard & = delete ("one guard is one read");

    ~RcuReadGuard() {
        detail::rcu_read_exit(m_slot);
    }

  private:
    /// Declared before m_slot and destroyed after ~RcuReadGuard()'s body calls
    /// detail::rcu_read_exit(m_slot), so preemption is re-enabled only after
    /// the read-side count drops (with interrupts still in their caller state).
    task::AutoPreemptDisabler m_preempt;
    detail::CpuRcu *m_slot;
};

/// Blocks until every RCU read section that began before this call has ended.
///
/// Behavior: coalesces concurrent callers into a shared grace period, scans
/// online CPUs, and waits only for CPUs with an active reader from an earlier
/// epoch, spinning briefly before sleeping with bounded backoff.
///
/// Pre:
///   - Called in normal thread context with interrupts and preemption enabled,
///     not on an idle thread, and not inside an RcuReadGuard or spin lock.
auto rcu_synchronize() -> void;

/// A pointer published to RCU readers and updated or retracted by serialized
/// writers.
template <typename T>
class RcuPointer final {
  public:
    /// Publishes |object| into an empty pointer.
    ///
    /// Behavior: stores |object| with release ordering so prior initialization
    /// is visible to any reader that loads it.
    auto publish(T *const object) -> void {
        DEBUG_ASSERT(m_object.load(std::memory_order_relaxed) == nullptr);
        m_object.store(object, std::memory_order_release);
    }

    /// Loads the current pointer inside |guard|.
    ///
    /// Behavior: returns a pointer valid only until |guard| ends.
    [[nodiscard]]
    auto read(RcuReadGuard const &guard [[clang::lifetimebound]]) const -> T * {
        (void)guard;
        return m_object.load(std::memory_order_acquire);
    }

    auto read(RcuReadGuard const &&) const -> T * = delete ("guard must outlive the pointer");

    /// Loads the current pointer for a writer that already holds the lock
    /// serializing updates to this pointer.
    [[nodiscard]]
    auto read_protected() const -> T * {
        return m_object.load(std::memory_order_acquire);
    }

    /// Atomically replaces the published pointer with |next| and returns the
    /// previous value.
    ///
    /// Behavior: transfers ownership of the returned pointer to the caller,
    /// which may free it only after rcu_synchronize() returns.
    [[nodiscard]]
    auto exchange(T *const next) -> T * {
        return m_object.exchange(next, std::memory_order_acq_rel);
    }

    /// Clears the pointer so subsequent readers see nullptr and returns the
    /// previous value.
    ///
    /// Behavior: transfers ownership of the returned pointer to the caller,
    /// which may free it only after rcu_synchronize() returns.
    [[nodiscard]]
    auto retract() -> T * {
        return exchange(nullptr);
    }

  private:
    std::atomic<T *> m_object{nullptr};
};
} // namespace ours::sync

#endif // #ifndef OURS_SYNC_RCU_HPP
