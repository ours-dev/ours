/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KCONCURRENT_CHAIN_LOCK_TRANSACTION_HPP
#define KCONCURRENT_CHAIN_LOCK_TRANSACTION_HPP 1

#include <arch/interrupt.hpp>
#include <arch/spin_hint.hpp>
#include <concurrent/chain_lock_guard.hpp>
#include <concurrent/chain_lock_transaction.hpp>
#include <lockdep/state_saver.hpp>
#include <ours/assert.hpp>
#include <ours/compiler.hpp>
#include <ours/sync/spin_lock.hpp>

namespace kconcurrent {
/// The kernel's chain lock transaction: the active one of each CPU, and what of the CPU's state an
/// operation holds while it runs.
///
/// A state saver is named by the tag a Guard of the same lock would be written with:
///   - lockdep::IrqSave: interrupts off.
///   - lockdep::IrqSaveAndPreemptDisable: interrupts and preemption off.
///   - ours::sync::NoIrqSave: nothing; interrupts are off already.
///
/// Every attempt runs with interrupts off: a handler that took a chain lock would begin a second
/// transaction on the CPU, or wait for a lock the CPU cannot release until the handler returns.
class ChainLockTransaction: public concurrent::ChainLockTransaction<ChainLockTransaction> {
    using Base = concurrent::ChainLockTransaction<ChainLockTransaction>;
    friend Base;

  public:
    template <typename Tag>
    struct StateSaver;

    struct Relax {
        FORCE_INLINE
        auto operator()() const -> void {
            arch::spin_hint();
        }
    };

    /// The transaction active on this CPU, or null.
    ///
    /// Pre:
    ///   - the caller cannot migrate, or the answer is another CPU's.
    static auto active() -> ChainLockTransaction *;

    /// Takes the active transaction out of this CPU's slot, for a thread about to be switched away
    /// from inside it.
    ///
    /// Returns:
    ///   - what put_back() takes; null when none was active.
    ///
    /// Pre:
    ///   - interrupts are off.
    ///   - it holds no chain lock.
    [[nodiscard]]
    static auto set_aside() -> ChainLockTransaction * {
        auto *const transaction = active();
        DEBUG_ASSERT(transaction == nullptr || transaction->num_locks_held() == 0);
        set_active(nullptr);
        return transaction;
    }

    /// After the switch back, on whatever CPU that is: |transaction| is the active one again.
    ///
    /// Pre:
    ///   - none is active.
    static auto put_back(ChainLockTransaction *const transaction) -> void {
        DEBUG_ASSERT(active() == nullptr);
        set_active(transaction);
    }

  private:
    static auto set_active(ChainLockTransaction *transaction) -> void;
};

/// Each saver saves when constructed and restores when destroyed; relax() is what happens between
/// two attempts.
template <>
struct ChainLockTransaction::StateSaver<ours::sync::NoIrqSave> {
    StateSaver() {
        save();
    }

    auto relax() -> void {
        restore();
        arch::spin_hint();
        save();
    }

    auto save() -> void {
        DEBUG_ASSERT(arch::irqs_disabled());
    }

    auto restore() -> void {}
};

template <>
struct ChainLockTransaction::StateSaver<lockdep::IrqSave> {
    StateSaver() {
        save();
    }

    ~StateSaver() {
        restore();
    }

    StateSaver(StateSaver const &) = delete;
    auto operator=(StateSaver const &) -> StateSaver & = delete;

    auto relax() -> void {
        restore();
        arch::spin_hint();
        save();
    }

    auto save() -> void {
        m_irq = arch::local_irq_save_state();
    }

    auto restore() -> void {
        arch::local_irq_restore_state(m_irq);
    }

  private:
    arch::IrqSavedState m_irq{};
};

template <>
struct ChainLockTransaction::StateSaver<lockdep::IrqSaveAndPreemptDisable> {
    StateSaver() {
        save();
    }

    ~StateSaver() {
        restore();
    }

    StateSaver(StateSaver const &) = delete;
    auto operator=(StateSaver const &) -> StateSaver & = delete;

    auto relax() -> void {
        restore();
        arch::spin_hint();
        save();
    }

    auto save() -> void {
        m_irq = arch::local_irq_save_state();
        ours::sync::spinlock::priv::disable_preemption();
    }

    /// Preemption first, so that a reschedule that waited for it runs with interrupts still off.
    auto restore() -> void {
        ours::sync::spinlock::priv::enable_preemption();
        arch::local_irq_restore_state(m_irq);
    }

  private:
    arch::IrqSavedState m_irq{};
};

/// Holds one chain lock of the active transaction for a scope.
template <typename Lock = concurrent::ChainLock<ChainLockTransaction>>
using ChainLockGuard = concurrent::ChainLockGuard<Lock>;

} // namespace kconcurrent

#endif // #ifndef KCONCURRENT_CHAIN_LOCK_TRANSACTION_HPP
