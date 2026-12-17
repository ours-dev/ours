/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_SPIN_LOCK_HPP
#define OURS_SYNC_SPIN_LOCK_HPP 1

#include <ours/assert.hpp>
#include <ours/sync/config.hpp>
#include <ours/sync/priv/lock_name_storage.hpp>
#include <ours/task/types.hpp>
#include <ours/types.hpp>

#include <atomic>
#include <tuple>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/interrupt.hpp>
#include <lockdep/lock_policy.hpp>
#include <lockdep/lock_traits.hpp>
#include <lockdep/state_saver.hpp>
#include <ustl/util/enum_bits.hpp>
#include <ustl/util/noncopyable.hpp>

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

        USTL_NO_MOVEABLE_AND_COPYABLE(SpinLock);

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
        auto disable_preemption() -> void;
        auto enable_preemption() -> void;

        /// Move this CPU's count of spin locks held (SpinLock::num_held_cpu()). For a lock held
        /// like a spin lock without being one (ChainSpinLock), so what reads the count (page fault
        /// path, lockup report, the reschedule's "a lock is held" assertion) still sees it.
        auto note_lock_taken() -> void;
        auto note_lock_dropped() -> void;
    } // namespace priv

    /// Option tag for taking a SpinLock when interrupts are already disabled.
    struct NoIrqSave final {};
    constexpr auto NO_IRQ_SAVE = NoIrqSave{};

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
        -> ustl::traits::IntConstant<spin_lock_traits_options<Options>()>;

    /// Policy for acquiring a SpinLock when interrupts are already disabled.
    template <typename LockType>
    struct NoIrqSavePolicy {
        struct State {};

        using ValidationGuard = lockdep::NullValidationGuard;

        static auto pre_validate(LockType &, State &) -> void {
            DEBUG_ASSERT(::arch::irqs_disabled());
        }

        TA_ACQUIRE(lock)
        TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(LockType &lock, State &) -> bool {
            lock.acquire();
            return true;
        }

        TA_RELEASE(lock)
        TA_NO_THREAD_SAFETY_ANALYSIS static auto release(LockType &lock, State &) -> void {
            lock.release();
        }
    };

    /// Policy for acquiring a SpinLock while saving and disabling interrupts.
    template <typename LockType>
    struct IrqSavePolicy {
        struct State {
            ::arch::IrqSavedState irq{};
        };

        using ValidationGuard = lockdep::NullValidationGuard;

        static auto pre_validate(LockType &, State &state) -> void {
            state.irq = ::arch::local_irq_save_state();
        }

        TA_ACQUIRE(lock)
        TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(LockType &lock, State &) -> bool {
            lock.acquire();
            return true;
        }

        TA_RELEASE(lock)
        TA_NO_THREAD_SAFETY_ANALYSIS static auto release(LockType &lock, State &state) -> void {
            lock.release();
            ::arch::local_irq_restore_state(state.irq);
        }
    };

    /// Policy for acquiring a SpinLock with preemption disabled and interrupts enabled.
    /// ValidationGuard disables interrupts around held-list updates so an interrupt
    /// taking an irq-safe lock cannot observe the CPU's held list mid-mutation.
    template <typename LockType>
    struct PreemptDisablePolicy {
        struct State {};

        using ValidationGuard = ::arch::AutoInterruptDisabler;

        static auto pre_validate(LockType &, State &) -> void {
            priv::disable_preemption();
        }

        TA_ACQUIRE(lock)
        TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(LockType &lock, State &) -> bool {
            lock.acquire();
            return true;
        }

        TA_RELEASE(lock)
        TA_NO_THREAD_SAFETY_ANALYSIS static auto release(LockType &lock, State &) -> void {
            lock.release();
            priv::enable_preemption();
        }
    };

    /// Policy for acquiring a SpinLock with both interrupts saved/disabled and
    /// preemption disabled. Re-enables preemption before restoring interrupts so any
    /// flushed local reschedule enters `reschedule_common()` with interrupts off.
    template <typename LockType>
    struct IrqSaveAndPreemptDisablePolicy {
        struct State {
            ::arch::IrqSavedState irq{};
        };

        using ValidationGuard = lockdep::NullValidationGuard;

        static auto pre_validate(LockType &, State &state) -> void {
            state.irq = ::arch::local_irq_save_state();
            priv::disable_preemption();
        }

        TA_ACQUIRE(lock)
        TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(LockType &lock, State &) -> bool {
            lock.acquire();
            return true;
        }

        TA_RELEASE(lock)
        TA_NO_THREAD_SAFETY_ANALYSIS static auto release(LockType &lock, State &state) -> void {
            lock.release();
            priv::enable_preemption();
            ::arch::local_irq_restore_state(state.irq);
        }
    };

    template <Option Options>
    auto lockdep_policy(SpinLock<Options> *, NoIrqSave *) -> NoIrqSavePolicy<SpinLock<Options>>;

    template <Option Options>
    auto lockdep_policy(SpinLock<Options> *, lockdep::IrqSave *)
        -> IrqSavePolicy<SpinLock<Options>>;

    template <Option Options>
    auto lockdep_policy(SpinLock<Options> *, lockdep::PreemptDisable *)
        -> PreemptDisablePolicy<SpinLock<Options>>;

    template <Option Options>
    auto lockdep_policy(SpinLock<Options> *, lockdep::IrqSaveAndPreemptDisable *)
        -> IrqSaveAndPreemptDisablePolicy<SpinLock<Options>>;

    /// Makes `Guard guard{lock}` on any SpinLock a compile error (see lockdep::OptionRequired):
    /// acquire() touches neither interrupts nor preemption, so an option-less Guard would hold the
    /// lock with both enabled. Write `Guard<SpinLock, IrqSave>` (every spin lock held with
    /// interrupts off), or `Guard<SpinLock, IrqSaveAndPreemptDisable>` where the scope reaches
    /// reschedule_common() or wakes a thread, so the reschedule a wake asks for waits until the
    /// lock is dropped.
    ///
    /// DEFAULT_OPTIONS is not honoured as a default: preemption alone is wrong for locks also taken
    /// from interrupt context, and a thread's PreemptionState does not exist yet for the locks the
    /// boot takes first.
    template <Option Options>
    auto lockdep_option_required(SpinLock<Options> *) -> void;

} // namespace spinlock

using spinlock::NO_IRQ_SAVE;
using spinlock::NoIrqSave;

using SpinLock = spinlock::SpinLock<spinlock::DEFAULT_OPTIONS>;
using MonitoredSpinLock = spinlock::SpinLock<spinlock::MONITORED_OPTIONS>;
using NoTraceSpinLock = spinlock::SpinLock<spinlock::NO_TRACE_OPTIONS>;

} // namespace ours::sync

#endif // #ifndef OURS_SYNC_SPIN_LOCK_HPP