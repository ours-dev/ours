/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_SPIN_LOCK_HPP
#define OURS_SYNC_SPIN_LOCK_HPP 1

#include <ours/assert.hpp>
#include <ours/sync/basic_lock_policy.hpp>
#include <ours/sync/config.hpp>
#include <ours/sync/priv/lock_name_storage.hpp>
#include <ours/task/types.hpp>
#include <ours/types.hpp>

#include <atomic>
#include <tuple>
#include <type_traits>

#include <arch/interrupt.hpp>
#include <lockdep/lock_traits.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::sync {
namespace spinlock {
    /// Monitored and NoTrace are placeholders: they name real axes of the design but nothing reads
    /// them today, so selecting them changes no lock's behaviour.
    enum class Option {
        /// For the lockup detector: a monitored lock would time its own critical section, so a CPU
        /// wedged holding one can be spotted. Not read yet.
        Monitored = 0_bit,

        /// For lockdep: the dependency tracker takes spin locks of its own, so
        /// the locks beneath it opt into `ValidationOptions::TrackingDisabled`
        /// via this flag and stay out of the dependency graph.
        NoTrace = 1_bit,

        /// The preemption state the caller wants held across the critical section. Acquiring and
        /// releasing touch neither preemption nor interrupts: the Guard a caller wraps around the
        /// lock owns that, through the `lockdep_policy` declarations at the bottom of this header.
        DisablePreempt = 2_bit,

        /// Unimplemented, and unsafe to ignore quietly, so asking for it fails to compile: see the
        /// static_assert in SpinLock.
        DisableIrq = 3_bit,
    };
    USTL_ENABLE_ENUM_BITMASK(Option);

    /// The lock is bare: none of these options changes what acquire()/release() do to the running
    /// thread's state, and DisablePreempt here does not make an option-less Guard hold preemption
    /// off; such a Guard is refused at compile time (lockdep_option_required() below).
    constexpr static auto DEFAULT_OPTIONS = Option::DisablePreempt;

    constexpr static auto MONITORED_OPTIONS = Option::Monitored | Option::DisablePreempt;

    constexpr static auto NO_TRACE_OPTIONS = Option::NoTrace | Option::DisablePreempt;

    template <Option Options>
    class TA_CAPABILITY("SpinLock") SpinLock
        : public priv::LockNameStorage<SpinLock<Options>, LOCK_TRACING_ENABLED> {
        using Self = SpinLock;

      public:
        /// Unused until the lockup detector and lockdep are wired in.
        constexpr static auto IS_MONITORED = !!(Options & Option::Monitored);

        constexpr static auto IS_NO_TRACE = !!(Options & Option::NoTrace);

        static auto num_held() -> usize;

        static auto num_held_cpu() -> usize;

        explicit constexpr SpinLock() : m_lockval(0) {}

        ~SpinLock();

        TA_ACQUIRE() auto acquire() -> void;

        TA_TRY_ACQUIRE(true) auto try_acquire() -> bool;

        TA_RELEASE() auto release() -> void;

        TA_ACQUIRE() auto acquire_irq_save(::arch::IrqSavedState &state) -> void {
            state = ::arch::local_irq_save_state();
            acquire();
        }

        /// Order matters: drop the lock before interrupts come back, or an interrupt taken in the
        /// window can reach for this same lock and self-deadlock.
        TA_RELEASE() auto release_irq_restore(::arch::IrqSavedState state) -> void {
            release();
            ::arch::local_irq_restore_state(state);
        }

        auto is_locked() const -> bool;

        /// Whether this CPU holds the lock.
        auto is_held() const -> bool;

        /// TA_ASSERT: tells the analysis the lock is held from here on, for code that inherits a
        /// lock it cannot prove it holds.
        TA_ASSERT() auto assert_held() const -> void;

        SpinLock(SpinLock const &) = delete ("a lock is the one object all its users share");
        auto operator=(SpinLock const &)
            -> SpinLock & = delete ("a lock is the one object all its users share");

      private:
        /// The bare exchange, with no bookkeeping: acquire() and try_acquire() differ only in what
        /// they do when it reports failure. `holder` is the word's value on success, one plus the
        /// holder's CPU number.
        auto do_lock(usize holder) -> bool;

        /// Option::DisableIrq has nothing behind it: acquire() never touches interrupt state, so
        /// the lock would read as safer than it is. Interrupt-safe sections use
        /// acquire_irq_save()/release_irq_restore(), which keep the saved state on the caller's
        /// stack.
        static_assert(!(Options & Option::DisableIrq),
                      "Option::DisableIrq is not implemented; use "
                      "acquire_irq_save()/release_irq_restore() instead");

        std::atomic<usize> m_lockval;
    };

    namespace priv {
        /// Moves this CPU's count of spin locks held (SpinLock::num_held_cpu()), for a lock held
        /// like a spin lock without being one (ChainLock), so that the page fault path and the
        /// lockup report see it.
        auto note_lock_taken() -> void;
        auto note_lock_dropped() -> void;
    } // namespace priv

    template <Option Options>
    constexpr auto spin_lock_traits_options() -> lockdep::ValidationOptions {
        if constexpr (!!(Options & Option::NoTrace)) {
            return lockdep::ValidationOptions::IrqSafe |
                   lockdep::ValidationOptions::TrackingDisabled;
        }
        return lockdep::ValidationOptions::IrqSafe;
    }

    template <Option Options>
    constexpr auto lock_dep_extract_traits_helper(SpinLock<Options> *)
        -> std::integral_constant<lockdep::ValidationOptions, spin_lock_traits_options<Options>()>;

    template <Option Options>
    auto lockdep_policy(SpinLock<Options> *, lockdep::OptionTag<NoIrqSave> *)
        -> BasicLockPolicy<SpinLock<Options>, NoIrqSave>;

    template <Option Options>
    auto lockdep_policy(SpinLock<Options> *, lockdep::OptionTag<lockdep::IrqSave> *)
        -> BasicLockPolicy<SpinLock<Options>, lockdep::IrqSave>;

    template <Option Options>
    auto lockdep_policy(SpinLock<Options> *, lockdep::OptionTag<lockdep::PreemptDisable> *)
        -> BasicLockPolicy<SpinLock<Options>, lockdep::PreemptDisable>;

    template <Option Options>
    auto lockdep_policy(SpinLock<Options> *,
                        lockdep::OptionTag<lockdep::IrqSaveAndPreemptDisable> *)
        -> BasicLockPolicy<SpinLock<Options>, lockdep::IrqSaveAndPreemptDisable>;

    /// Makes `Guard guard{lock}` on any SpinLock a compile error (see lockdep::OptionRequired).
    ///
    /// Behavior: acquire() touches neither interrupts nor preemption, so a Guard without an option
    /// would hold the lock with both enabled. `Guard guard{lock, IrqSave}` is for every spin lock,
    /// and `Guard guard{lock, IrqSaveAndPreemptDisable}` for a scope that reaches
    /// reschedule_common() or wakes a thread, so that the reschedule waits until the lock is
    /// dropped. DEFAULT_OPTIONS is no default here: preemption alone is wrong for a lock taken from
    /// interrupt context, and the locks the boot takes first come before any PreemptionState.
    template <Option Options>
    auto lockdep_option_required(SpinLock<Options> *) -> void;

} // namespace spinlock

using SpinLock = spinlock::SpinLock<spinlock::DEFAULT_OPTIONS>;
using MonitoredSpinLock = spinlock::SpinLock<spinlock::MONITORED_OPTIONS>;
using NoTraceSpinLock = spinlock::SpinLock<spinlock::NO_TRACE_OPTIONS>;

} // namespace ours::sync

#endif // #ifndef OURS_SYNC_SPIN_LOCK_HPP