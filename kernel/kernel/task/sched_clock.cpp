#include <ours/task/sched_clock.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer_queue.hpp>

namespace ours::task {
using time::SteadyClock;
using time::TimerQueue;

auto SchedClock::update_clock() -> SchedTime {
    if (!!(m_clock_flags & ClockFlags::ActSkip)) {
        return m_sched_clock;
    }

    // The kernel clock is typed; the scheduler's arithmetic is not. One of the three places the
    // boundary is crossed (see to_sched_time in sched/types.hpp), here rather than deeper so every
    // expression below stays in a single arithmetic.
    auto const now = to_sched_time(SteadyClock::now());
    auto const delta = now - m_prev_real_clock;

    // |now|, not m_sched_clock: this field is the previous real reading, which makes |delta| above
    // mean "real time elapsed since the last update". A skipped update (ActSkip, above) does not
    // reach here, so the interval it covers is folded into the next delta rather than lost: the
    // request/accept handshake wants the clock deferred, not frozen.
    m_prev_real_clock = now;
    if (delta > SchedDuration{0}) {
        m_sched_clock += delta;
    }

    m_clock_flags = ClockFlags::Updated;
    return m_sched_clock;
}

/// Into this CPU's timer queue, not the device: the queue is the device's one writer and arms it
/// for the earlier of this and its own head, so a timer due before the slice ends still fires on
/// time. From the clock's last real reading, not a new one: every caller is a pick, and the
/// reschedule that picks updated this clock on its way in (Scheduler::reschedule_common()), so a
/// second read would cost a clock-source read (an HPET's is slow) and move the deadline by that
/// much. When that update was skipped (ActSkip), the last reading is the one taken by the enqueue
/// that asked for the skip, and the slice comes out shorter by that much.
auto SchedClock::set_preemption_deadline(SchedDuration delta) -> void {
    // Back across the boundary: the queue takes a TimePoint, so the deadline
    // is assembled in the scheduler's arithmetic and converted once.
    auto const deadline = m_prev_real_clock + delta;
    TimerQueue::get().set_preemption_deadline(to_time_point(deadline));
}

auto SchedClock::clear_preemption_deadline() -> void {
    TimerQueue::get().set_preemption_deadline(INFINITE_TIME);
}

} // namespace ours::task