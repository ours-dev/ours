/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef OURS_TASK_AUTO_PREEMPT_DISABLER_HPP
#define OURS_TASK_AUTO_PREEMPT_DISABLER_HPP 1

#include <ours/task/thread.hpp>

namespace ours::task {
/// Holds off preemption of the current thread on this CPU for a scope. While one is alive, a
/// reschedule that becomes due is only recorded (RescheduleRequest) and carried out when
/// the last disabler goes out of scope; interrupt handlers are included.
///
/// It does not make the scope non-blocking: a thread that sleeps or takes a contended mutex still
/// switches away. Requests to other CPUs are still delivered immediately; AutoEagerReschedDisabler
/// batches those too. Pass `Defer` to construct one without disabling anything yet, and call
/// disable() later.
class [[nodiscard("name the guard so preemption stays off for the scope")]] AutoPreemptDisabler {
  public:
    enum DeferType { Defer };

    /// |m_disabled| means "this object is holding preemption off": it starts false and disable()
    /// turns it on.
    FORCE_INLINE
    AutoPreemptDisabler()
        : m_disabled(false) {
        disable();
    }

    FORCE_INLINE
    AutoPreemptDisabler(DeferType defer)
        : m_disabled(false) {}

    AutoPreemptDisabler(AutoPreemptDisabler const &) =
        delete ("one scope gives its count back once");
    auto operator=(AutoPreemptDisabler const &)
        -> AutoPreemptDisabler & = delete ("one scope gives its count back once");

    FORCE_INLINE
    ~AutoPreemptDisabler() {
        enable();
    }

    FORCE_INLINE
    auto enable() -> void {
        if (m_disabled) {
            m_disabled = false;
            Thread::Current::preemption_state().enable_preemption();
        }
    }

    FORCE_INLINE
    auto disable() -> void {
        if (!m_disabled) {
            m_disabled = true;
            Thread::Current::preemption_state().disable_preemption();
        }
    }

  private:
    /// Whether this scope still holds preemption off. A scope object's one
    /// fact, so it has no word to share.
    bool m_disabled = false;
};

/// The stronger form of AutoPreemptDisabler: holds off delivering reschedules to every CPU, not
/// just this one. Local preemption is suppressed as above, and no reschedule IPI is sent to a
/// remote CPU that becomes due during the scope; both kinds accumulate in PreemptionState's pending
/// mask and go out together when the count drops to zero, so an interrupt handler that wakes
/// several threads across several CPUs sends one IPI per CPU (the interrupt entry raises both
/// counts itself, irq::enter_trap()).
///
/// Preemption of this thread is off as well while the eager count is raised
/// (is_preemption_enabled()). Blocking operations remain allowed.
class [[nodiscard("name the guard so eager rescheduling stays off for the scope")]]
AutoEagerReschedDisabler {
  public:
    enum DeferType { Defer };

    /// As in AutoPreemptDisabler: m_disabled starts false, and disable() takes the hold.
    FORCE_INLINE
    AutoEagerReschedDisabler()
        : m_disabled(false) {
        disable();
    }

    FORCE_INLINE
    AutoEagerReschedDisabler(DeferType)
        : m_disabled(false) {}

    AutoEagerReschedDisabler(AutoEagerReschedDisabler const &) =
        delete ("one scope gives its count back once");
    auto operator=(AutoEagerReschedDisabler const &)
        -> AutoEagerReschedDisabler & = delete ("one scope gives its count back once");

    FORCE_INLINE
    ~AutoEagerReschedDisabler() {
        enable();
    }

    FORCE_INLINE
    auto enable() -> void {
        if (m_disabled) {
            m_disabled = false;
            Thread::Current::preemption_state().enable_eager_reschedule();
        }
    }

    FORCE_INLINE
    auto disable() -> void {
        if (!m_disabled) {
            m_disabled = true;
            Thread::Current::preemption_state().disable_eager_reschedule();
        }
    }

  private:
    /// Whether this scope still holds eager rescheduling off. A scope
    /// object's one fact, so it has no word to share.
    bool m_disabled = false;
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_AUTO_PREEMPT_DISABLER_HPP