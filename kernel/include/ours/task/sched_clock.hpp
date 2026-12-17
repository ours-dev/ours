/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHED_CLOCK_HPP
#define OURS_TASK_SCHED_CLOCK_HPP 1

#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/task/scheduler_types.hpp>

namespace ours::task {
/// This CPU's scheduler clock: what time it is for scheduling decisions, and when to be interrupted
/// next. It holds two clocks of the same type: the scheduler's own, a freezable view of the steady
/// clock that advances by real elapsed time except across an update the caller asked to skip (whose
/// interval is folded into the next one), and the last real reading it advanced from.
/// set_preemption_deadline() and clear_preemption_deadline() are not about telling the time; they
/// live here because "when should this CPU be interrupted next" is answered in the same breath as
/// "what time is it".
class SchedClock {
    using Self = SchedClock;

  public:
    auto update_clock() -> SchedTime;

    auto request_skip_next_clock_update() -> void {
        m_clock_flags |= ClockFlags::ReqSkip;
    }

    auto accept_skip_next_clock_update() -> void {
        if (!!(m_clock_flags & ClockFlags::ReqSkip)) {
            m_clock_flags = ClockFlags::ActSkip;
        }
    }

    auto note_clock_updated() -> void {
        m_clock_flags = ClockFlags::Updated;
    }

    /// This CPU's preemption deadline, |delta| past the clock's last real
    /// reading, in its timer queue (TimerQueue::set_preemption_deadline()). For a pick,
    /// which has just updated the clock. On this CPU, interrupts off.
    auto set_preemption_deadline(SchedDuration delta) -> void;

    /// No preemption deadline on this CPU: it runs its idle thread.
    auto clear_preemption_deadline() -> void;

    FORCE_INLINE
    auto clock() const -> SchedTime {
        return m_sched_clock;
    }

  private:
    enum class ClockFlags {
        ReqSkip = 0x01,
        ActSkip = 0x02,
        Updated = 0x04,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(ClockFlags);

    SchedTime m_sched_clock;
    SchedTime m_prev_real_clock;
    ClockFlags m_clock_flags;
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHED_CLOCK_HPP