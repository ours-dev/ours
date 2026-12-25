/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHED_CLOCK_HPP
#define OURS_TASK_SCHED_CLOCK_HPP 1

#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/task/scheduler_types.hpp>

namespace ours::task {
/// This CPU's scheduler clock: what time it is for scheduling decisions, and when to be interrupted
/// next. update_clock() brings it to the steady clock's reading, never backwards, and clock()
/// answers the same until the next one. set_preemption_deadline() and clear_preemption_deadline()
/// are not about telling the time; they live here because "when should this CPU be interrupted
/// next" is answered in the same breath as "what time is it".
class SchedClock {
    using Self = SchedClock;

  public:
    auto update_clock() -> SchedTime;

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
    SchedTime m_sched_clock;
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHED_CLOCK_HPP