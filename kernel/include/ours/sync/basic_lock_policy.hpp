/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_BASIC_LOCK_POLICY_HPP
#define OURS_SYNC_BASIC_LOCK_POLICY_HPP 1

#include <ours/assert.hpp>
#include <ours/compiler.hpp>

#include <type_traits>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/interrupt.hpp>
#include <lockdep/lock_policy.hpp>
#include <lockdep/state_saver.hpp>

namespace ours::sync {
/// Option for taking a lock when interrupts are already disabled.
struct NoIrqSaveTag final {};
inline constexpr NoIrqSaveTag NoIrqSave{};

namespace priv {
    auto disable_preemption() -> void;
    auto enable_preemption() -> void;
} // namespace priv

/// What of the CPU's state |Option| changes while a lock is held: save() changes it, restore() puts
/// it back.
///
/// IRQS_OFF says whether interrupts are off in between. Plain data, with no destructor, so that a
/// Guard can give up its lock with the state (lockdep::Guard::take()).
template <auto Option>
struct CpuState;

template <>
struct CpuState<lockdep::NoOption> {
    static constexpr bool IRQS_OFF = false;

    auto save() -> void {}
    auto restore() -> void {}
};

template <>
struct CpuState<NoIrqSave> {
    static constexpr bool IRQS_OFF = true;

    auto save() -> void {
        DEBUG_ASSERT(::arch::irqs_disabled());
    }

    auto restore() -> void {}
};

template <>
struct CpuState<lockdep::IrqSave> {
    static constexpr bool IRQS_OFF = true;

    ::arch::IrqSavedState irq{};

    auto save() -> void {
        irq = ::arch::local_irq_save_state();
    }

    auto restore() -> void {
        ::arch::local_irq_restore_state(irq);
    }
};

template <>
struct CpuState<lockdep::PreemptDisable> {
    static constexpr bool IRQS_OFF = false;

    auto save() -> void {
        priv::disable_preemption();
    }

    auto restore() -> void {
        priv::enable_preemption();
    }
};

template <>
struct CpuState<lockdep::IrqSaveAndPreemptDisable> {
    static constexpr bool IRQS_OFF = true;

    CpuState<lockdep::IrqSave> irq;
    [[no_unique_address]]
    CpuState<lockdep::PreemptDisable> preemption;

    auto save() -> void {
        preemption.save();
        irq.save();
    }

    /// Interrupts first, then preemption: restoring interrupts while preemption stays disabled
    /// keeps the critical section non-preemptible, and lets preemption.restore() observe the
    /// caller's restored interrupt state so it does not preempt inside an outer IRQ-off region.
    auto restore() -> void {
        irq.restore();
        preemption.restore();
    }
};

/// How a Guard holds a lock that is taken and released by acquire() and release() and needs nothing
/// else but the CPU's state changed as |Option| says.
///
/// A lock declares it for each option it may be held with, and for no other:
///
///     auto lockdep_policy(LocalLock *, lockdep::OptionTag<lockdep::IrqSave> *)
///         -> BasicLockPolicy<LocalLock, lockdep::IrqSave>;
///
/// It is there to be used, and no lock has to: one that keeps a state of its own or does more to be
/// taken writes its own policy, as a ChainLock does to begin a transaction, and may still save the
/// CPU's state with CpuState.
template <typename LockType, auto Option>
struct BasicLockPolicy {
    using State = CpuState<Option>;

    /// An interrupt that takes a lock must not find the CPU's list of held locks half changed.
    using ValidationGuard = std::conditional_t<State::IRQS_OFF, lockdep::NullValidationGuard,
                                               ::arch::AutoInterruptDisabler>;

    static auto pre_validate(LockType &, State &state) -> void {
        state.save();
    }

    TA_ACQUIRE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(LockType &lock, State &) -> bool {
        lock.acquire();
        return true;
    }

    TA_RELEASE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto release(LockType &lock, State &state) -> void {
        lock.release();
        state.restore();
    }
};

} // namespace ours::sync

#endif // #ifndef OURS_SYNC_BASIC_LOCK_POLICY_HPP
