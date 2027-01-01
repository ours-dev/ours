/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef KCONCURRENT_CHAIN_LOCK_TRANSACTION_HPP
#define KCONCURRENT_CHAIN_LOCK_TRANSACTION_HPP 1

#include <arch/spin_hint.hpp>
#include <concurrent/chain_lock_guard.hpp>
#include <concurrent/chain_lock_transaction.hpp>
#include <ours/compiler.hpp>
#include <ours/sync/basic_lock_policy.hpp>

namespace kconcurrent {
/// The kernel's chain lock transaction: the active one of each CPU, and what of the CPU's state an
/// operation holds while it runs.
///
/// A state saver is named by the option a Guard of the same lock would be written with:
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
    template <auto Option>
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

  private:
    static auto set_active(ChainLockTransaction *transaction) -> void;
};

/// Saves the CPU's state when constructed and restores it when destroyed; relax() is what happens
/// between two attempts.
template <auto Option>
struct ChainLockTransaction::StateSaver {
    static_assert(ours::sync::CpuState<Option>::IRQS_OFF, "an attempt runs with interrupts off");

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
        m_cpu_state.save();
    }

    auto restore() -> void {
        m_cpu_state.restore();
    }

  private:
    ours::sync::CpuState<Option> m_cpu_state;
};

/// Holds one chain lock of the active transaction for a scope.
template <typename Lock = concurrent::ChainLock<ChainLockTransaction>>
using ChainLockGuard = concurrent::ChainLockGuard<Lock>;

} // namespace kconcurrent

#endif // #ifndef KCONCURRENT_CHAIN_LOCK_TRANSACTION_HPP
