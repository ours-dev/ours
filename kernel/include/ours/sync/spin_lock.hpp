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
    /// Two of these are placeholders for machinery this kernel does not have
    /// yet. They are kept because they name real axes of the design -- being
    /// watched by a lockup detector and being left out of lockdep's graph are
    /// separate concerns, not two spellings of one -- but neither is read
    /// anywhere today, so do not expect a lock to behave differently for
    /// selecting them.
    enum class Option {
        /// For the lockup detector: a monitored lock times its own critical
        /// section, so a CPU wedged holding one can be spotted. Unimplemented;
        /// there is no lockup detector here yet, and the detector is also why
        /// the axis has to exist at all -- it takes spin locks itself and must
        /// not recurse into its own instrumentation.
        Monitored = 0_bit,

        /// For lockdep: the dependency tracker takes spin locks of its own, so
        /// the locks beneath it opt into `ValidationOptions::TrackingDisabled`
        /// via this flag and stay out of the dependency graph.
        NoTrace = 1_bit,

        /// For the preemption state the caller wants held across the critical
        /// section. Acquiring and releasing touch neither preemption nor
        /// interrupts -- the Guard a caller wraps around the lock owns that,
        /// through the `lockdep_policy` declarations at the bottom of this
        /// header.
        DisablePreempt = 2_bit,

        /// Unimplemented, and unlike the two above this one would be unsafe to
        /// ignore quietly, so asking for it fails to compile. See the
        /// static_assert in SpinLock.
        DisableIrq = 3_bit,
    };
    USTL_ENABLE_ENUM_BITMASK(Option);

    /// None of these changes what acquire()/release() do to the running
    /// thread's state: the lock is bare, and preemption is the Guard's
    /// concern. Monitored, NoTrace and DisablePreempt only select how much
    /// bookkeeping the lock will eventually do. In particular DisablePreempt
    /// here does not make an option-less Guard hold preemption off: such a
    /// Guard would disable nothing at all, and is refused at compile time --
    /// see lockdep_option_required() below.
    constexpr static auto DEFAULT_OPTIONS = Option::DisablePreempt;

    constexpr static auto MONITORED_OPTIONS = Option::Monitored | Option::DisablePreempt;

    constexpr static auto NO_TRACE_OPTIONS = Option::NoTrace | Option::DisablePreempt;

    template <Option Options>
    class TA_CAPABILITY("SpinLock") SpinLock
        : public priv::LockNameStorage<SpinLock<Options>, LOCK_TRACING_ENABLED> {
        using Self = SpinLock;

      public:
        /// Both are unused: they are here ready for the lockup detector and
        /// lockdep to be wired in, and are what those call sites will test.
        constexpr static auto IS_MONITORED = !!(Options & Option::Monitored);

        constexpr static auto IS_NO_TRACE = !!(Options & Option::NoTrace);

        static auto num_held() -> usize;

        static auto num_held_cpu() -> usize;

        explicit constexpr SpinLock() : m_lockval(0) {}

        ~SpinLock();

        /// Acquire the lock.
        TA_ACQUIRE() auto acquire() -> void;

        /// Try to acquire the lock, return true if success.
        TA_TRY_ACQUIRE(true) auto try_acquire() -> bool;

        /// Release the lock.
        TA_RELEASE() auto release() -> void;

        TA_ACQUIRE() auto acquire_irq_save(::arch::IrqSavedState &state) -> void {
            state = ::arch::local_irq_save_state();
            acquire();
        }

        /// Order matters: the lock has to be dropped before interrupts come
        /// back. Restoring first leaves a window in which an interrupt taken
        /// on this CPU can reach for this same lock and self-deadlock.
        TA_RELEASE() auto release_irq_restore(::arch::IrqSavedState state) -> void {
            release();
            ::arch::local_irq_restore_state(state);
        }

        auto is_locked() const -> bool;

        /// Return whether this lock is being held on the current CPU.
        auto is_held() const -> bool;

        /// TA_ASSERT: tells the analysis the lock is held from here on,
        /// for code that inherits a lock it cannot prove it holds.
        TA_ASSERT() auto assert_held() const -> void;

        USTL_NO_MOVEABLE_AND_COPYABLE(SpinLock);

      private:
        /// The bare exchange, with no bookkeeping around it. acquire() and
        /// try_acquire() both come through here and differ only in what they
        /// do when it reports failure. `holder` is the state the word takes
        /// on success, one plus the holder's CPU number.
        auto do_lock(usize holder) -> bool;

        /// Nothing stands behind Option::DisableIrq: acquire() never touches
        /// the interrupt state, so a lock declared with it would be no safer
        /// than a plain one while reading as though it were. Interrupt-safe
        /// sections go through acquire_irq_save()/release_irq_restore(),
        /// which keep the saved state on the caller's stack, where nesting
        /// still works. Refuse to compile rather than quietly do nothing.
        static_assert(!(Options & Option::DisableIrq),
                      "Option::DisableIrq is not implemented; use "
                      "acquire_irq_save()/release_irq_restore() instead");

        std::atomic<usize> m_lockval;
    };

    namespace priv {
        auto disable_preemption() -> void;
        auto enable_preemption() -> void;

        /// Move this CPU's count of spin locks held (SpinLock::num_held_cpu()).
        /// SpinLock does it itself; they are for a lock that is held like a
        /// spin lock without being one (ChainSpinLock), so that what reads the
        /// count -- the page fault path, the lockup report, the reschedule's
        /// "a lock is held" assertion -- still sees it.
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

    /// Makes `Guard guard{lock}` on any SpinLock a compile error; see
    /// lockdep::OptionRequired. acquire() touches neither interrupts nor
    /// preemption, so an option-less Guard -- which the deduction guide
    /// produces from the most natural spelling there is -- held the lock with
    /// both enabled.
    ///
    /// Refusing it was chosen over quietly honouring DEFAULT_OPTIONS
    /// (DisablePreempt) as the Guard's default, for two reasons. Preemption
    /// alone is the wrong answer for every lock also taken from interrupt
    /// context -- the run queues, the wait queues, the IPI mailboxes -- so a
    /// default would only have moved the audit from every call site to the
    /// ones that silently needed more. AutoPreemptDisabler reaches the current
    /// thread's PreemptionState, which does not exist yet for the locks the
    /// boot takes before the first thread is set up.
    ///
    /// What to write instead is the rule the tree follows: `Guard<SpinLock,
    /// IrqSave>` -- every spin lock held with interrupts off -- and
    /// `Guard<SpinLock, IrqSaveAndPreemptDisable>` where the scope reaches
    /// reschedule_common() or wakes a thread, so that the reschedule a wake
    /// asks for waits until the lock is dropped.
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