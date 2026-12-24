#include <ours/task/sched_clock.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer_queue.hpp>

namespace ours::task {
using time::SteadyClock;
using time::TimerQueue;

auto SchedClock::update_clock() -> SchedTime {
    // The kernel clock is typed; the scheduler's arithmetic is not. One of the three places the
    // boundary is crossed (see to_sched_time in sched/types.hpp), here rather than deeper so every
    // expression below stays in a single arithmetic.
    auto const now = to_sched_time(SteadyClock::now());
    if (now > m_sched_clock) {
        m_sched_clock = now;
    }
    return m_sched_clock;
}

/// Into this CPU's timer queue, not the device: the queue is the device's one writer and arms it
/// for the earlier of this and its own head, so a timer due before the slice ends still fires on
/// time. From the clock's last reading, not a new one: every caller is a pick, and the reschedule
/// that picks read this clock on its way in (RunQueueGuard), so a second read would cost a
/// clock-source read (an HPET's is slow) and move the deadline by that much.
auto SchedClock::set_preemption_deadline(SchedDuration delta) -> void {
    // Back across the boundary: the queue takes a TimePoint, so the deadline
    // is assembled in the scheduler's arithmetic and converted once.
    auto const deadline = m_sched_clock + delta;
    TimerQueue::get().set_preemption_deadline(to_time_point(deadline));
}

auto SchedClock::clear_preemption_deadline() -> void {
    TimerQueue::get().set_preemption_deadline(INFINITE_TIME);
}

} // namespace ours::task