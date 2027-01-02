/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TIME_TIMER_QUEUE_HPP
#define OURS_TIME_TIMER_QUEUE_HPP 1

#include <ours/chrono.hpp>
#include <ours/init.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/time/timer.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
#include <gktl/canary.hpp>
#include <ustl/collections/intrusive/set.hpp>

namespace ours::time {
/// The per-CPU timer engine: every CPU owns exactly one, reached through `TimerQueue::get()`, and a
/// `Timer` is always queued on the CPU that activated it. The per-clock split is the private
/// `ClockBase` array below.
///
/// Locking: one spin lock per queue, taken with interrupts off, covers the timer sets and the
/// programmed deadline. A Timer finds and locks the queue it is on from another CPU through
/// with_queue_locked(). Handlers run with the lock released (run_expired_timers() drops it around
/// each one), so a handler can re-arm itself or cancel another timer.
///
/// Besides its timers the queue holds one deadline that is not a timer: the end of the running
/// thread's slice (set_preemption_deadline()). The device is armed for the earlier of it and the
/// queue's head, so the queue stays the one writer of the device and nothing ticks to find out
/// whether a slice is over. The scheduler writes it under its run queue lock, so that lock comes
/// before this one.
class TimerQueue {
    using Self = TimerQueue;

  public:
    /// |cpu|'s queue, empty.
    ///
    /// Behavior: made for every possible CPU before any of them but the boot CPU runs, since a
    /// timer may be activated for a CPU that has not started.
    explicit TimerQueue(CpuNum cpu);

    ~TimerQueue() = default;

    /// This CPU's queue, or |cpu|'s.
    FORCE_INLINE
    static auto get() -> Self & {
        return PER_CPU.get();
    }
    FORCE_INLINE
    static auto get(CpuNum const cpu) -> Self & {
        return PER_CPU.get(cpu);
    }
    static mm::CpuLocal::Object<Self> PER_CPU;

    /// Runs every timer on this CPU whose deadline has passed, then reprograms the tick.
    ///
    /// Behavior: across all clocks, unless they are held off (m_hold_off_until).
    /// Called from the tick, in interrupt context, on this CPU only. A passed
    /// preemption deadline is taken first: the slot is emptied and
    /// Scheduler::on_preemption_deadline() asks for a reschedule at the
    /// interrupt's exit; the reschedule sets the next one.
    ///
    /// Returns:
    ///   - The number of timers that expired.
    auto run_expired_timers() -> usize;

    /// Sets this CPU's preemption deadline to |deadline| and arms the tick device when it becomes
    /// the earliest event on the queue.
    ///
    /// Behavior: `INFINITE_TIME` clears the preemption slot while the CPU runs its idle thread.
    /// When |reading| differs from `TimePoint<>::min()`, device programming measures the countdown
    /// from |reading| instead of sampling `SteadyClock` again. Device refusals trigger a
    /// self-directed timer IPI once interrupts return so device replacement never nests inside the
    /// run queue lock.
    ///
    /// Pre:
    ///   - Called on this CPU's queue with interrupts disabled.
    auto set_preemption_deadline(TimePoint<> deadline, TimePoint<> reading = TimePoint<>::min())
        -> void;

    /// Arms the tick device for the earliest deadline from scratch, forgetting what it was thought
    /// to be armed for. For the moment the device goes from a mode that ignores the queue's
    /// deadlines (periodic) to one that follows them (one-shot): the deadline recorded so far was
    /// never written to the hardware, and the ordinary reprogram would skip it as already armed. On
    /// this CPU's queue only.
    auto rearm_device() -> void;

    /// What the device is armed for: the earliest of the timers and the preemption deadline,
    /// INFINITE_TIME when nothing is due, and the earliest time there is when a programming was
    /// refused and what the device holds is not known. For the idle governor, which asks how long
    /// until this CPU is woken. On this CPU's queue only.
    [[nodiscard]]
    auto armed_deadline() -> TimePoint<>;

    /// rearm_device() that does not pass a refusal on: arms the device from scratch and answers
    /// whether it took the deadline. For TickDevice::on_device_refused(), itself the handler of a
    /// refusal, which asks again and decides what a second refusal means. A refusal is still
    /// counted. On this CPU's queue only.
    [[nodiscard]]
    auto try_rearm_device() -> bool;

    /// Moves every timer on |cpu|'s queue onto the calling CPU's, and arms this CPU's device for
    /// the earliest: |cpu| has gone offline, and a timer left on its queue would never fire. Called
    /// on any other CPU once |cpu| has stopped (TickDevice::stop_for_offline() cancelled its tick),
    /// so nothing runs |cpu|'s timers or arms new ones on its queue meanwhile; a timer on it may
    /// still be cancelled from any CPU, which takes |cpu|'s lock, held here throughout, so a timer
    /// is on one queue or the other at every moment.
    static auto take_over_from(CpuNum cpu) -> void;

    /// How many times a tick device has refused a deadline since boot, over
    /// all CPUs. Zero in a healthy run; for tests and diagnosis.
    [[nodiscard]]
    static auto num_refused_programs() -> usize;

    /// How many times |cpu|'s preemption deadline has passed since boot: how often the running
    /// thread's time was up there. Zero on a CPU that stayed idle (preempt.test).
    [[nodiscard]]
    static auto num_preemption_deadlines_passed(CpuNum cpu) -> u64;

    /// How many times |cpu|'s preemption deadline has been set since boot
    /// (set_preemption_deadline()): once per pick of a thread there. For benchmarks.
    [[nodiscard]]
    static auto num_preemption_deadline_sets(CpuNum cpu) -> u64;

    /// How many times |cpu|'s queue has written its timer device since boot: the reprograms not
    /// skipped as armed for the same deadline already, refused ones included.
    [[nodiscard]]
    static auto num_programs(CpuNum cpu) -> u64;

    /// How many times |cpu| has run its expired timers since boot: once per timer interrupt it
    /// took, from its own device in either mode or from a broadcast device's IPI. What an idle CPU
    /// is woken for (idle.stats).
    [[nodiscard]]
    static auto num_runs(CpuNum cpu) -> u64;

    /// How many passes on |cpu| held the device off since boot, and the time they held it for, in
    /// nanoseconds (their own lengths, capped). The second over the first is the average hold-off.
    [[nodiscard]]
    static auto num_held_passes(CpuNum cpu) -> u64;
    [[nodiscard]]
    static auto held_off_ns(CpuNum cpu) -> u64;

    [[nodiscard]]
    FORCE_INLINE
    auto cpunum() const -> CpuNum {
        return m_cpunum;
    }

  private:
    friend class Timer;
    friend struct TimerQueueTestAccess;

    /// One clock's worth of timers: the timers themselves plus the offset that maps this clock onto
    /// the monotonic time the tick device is programmed in.
    struct ClockBase {
        Timer::ActiveSet active;

        /// Offset = ClockTime - MonotonicTime: a deadline held in this clock becomes monotonic by
        /// subtracting it, and a monotonic instant becomes this clock's by adding it. Zero for
        /// every clock today, and nothing writes it; Boottime's would become non-zero the first
        /// time the machine suspends, since boot time keeps counting across a suspend and monotonic
        /// time does not.
        Duration offset{};
    };

    /// Stands in m_armed_deadline for "the device may hold anything": a deadline no timer can
    /// usefully have, as INFINITE_TIME is one at the other end of the range.
    static constexpr auto UNKNOWN_DEADLINE = TimePoint<>::min();

    /// Arms |timer| on the current CPU's queue with |deadline| and |on_expired|. Timer::activate()
    /// only forwards here; see it for the contract.
    static auto activate_timer(Timer &timer, Deadline deadline, Timer::Handler on_expired) -> void;

    /// Runs |fn(queue)| with the lock of the queue |timer| is on held and interrupts off, for a
    /// caller that may not be on that queue's CPU. The lock is per queue, and a timer is not
    /// necessarily cancelled where it was armed (a thread sleeps on CPU 0, is woken early,
    /// migrates, and cancels from CPU 1), so the lock to take is the one timer.m_queue names.
    /// m_queue is written under the queue lock (activate_timer()) and has to be read before any
    /// lock is held, so the value may be stale: hence the loop, which takes the lock the pointer
    /// names and reads the pointer again under it. If it still names this queue the timer cannot
    /// move, since moving requires this lock, and |fn| is safe; if not, the lock is dropped and the
    /// new value tried. The caller's work is passed in, not the lock passed out, so the lock never
    /// outlives a scope.
    ///
    /// |fn| is not called at all for a timer that has never been activated: m_queue is only ever
    /// set, never cleared, so null means "never been anywhere", not "not currently queued"
    /// (is_linked() answers that, from inside |fn|).
    template <typename F>
    TA_NO_THREAD_SAFETY_ANALYSIS static auto with_queue_locked(Timer &timer, F &&fn) -> void {
        for (;;) {
            auto *const queue = timer.m_queue.load(std::memory_order_acquire);
            if (!queue) {
                return;
            }

            {
                Guard guard{queue->m_lock, IrqSave};
                if (queue == timer.m_queue.load(std::memory_order_relaxed)) {
                    fn(*queue);
                    return;
                }
            }

            // Moved to another CPU's queue between the load and the lock.
            arch::spin_hint();
        }
    }

    TA_REQUIRES(m_lock)
    auto base_of(ClockId clockid) -> ClockBase &;

    /// Links an armed timer into its clock's set and leaves the tick device
    /// alone: for a pass that arms it once, when it is done.
    TA_REQUIRES(m_lock)
    auto insert_locked(Timer &timer) -> void;

    /// Links an armed timer into its clock's set and, if it became the
    /// earliest thing on this queue, reprograms the tick device.
    TA_REQUIRES(m_lock)
    auto enqueue_locked(Timer &timer) -> void;

    /// Unlinks a queued timer. Reprograms the tick device only when this is the current CPU's
    /// queue: another CPU's device is left to fire at the stale deadline and find nothing to do,
    /// which is cheaper than an IPI to tell it.
    TA_REQUIRES(m_lock)
    auto remove_locked(Timer &timer) -> void;

    /// The earliest deadline across all clocks, held off until m_hold_off_until, and the preemption
    /// deadline, which is not; or INFINITE_TIME.
    TA_REQUIRES(m_lock)
    [[nodiscard]]
    auto earliest_deadline_locked() const -> TimePoint<>;

    /// Unlinks and returns the earliest timer due at or before |now| on any clock, or null when
    /// nothing is due or |now| is within the hold-off. The timer comes back marked as owned by this
    /// CPU (m_active_cpu): claimed, not yet running, so a cancel() arriving between the caller
    /// dropping the lock and calling the handler sees it as busy and waits, not as finished and
    /// freeable.
    TA_REQUIRES(m_lock)
    auto pop_expired_locked(TimePoint<> now) -> Timer *;

    /// Programs the tick device for earliest_deadline_locked() unless it is known to be armed for
    /// exactly that already. A device that refuses is counted, leaves m_armed_deadline unknown so
    /// the next call tries again, and raises m_refused for notify_refusal(). Only for the current
    /// CPU's queue.
    TA_REQUIRES(m_lock)
    auto reprogram_locked(TimePoint<> reading = TimePoint<>::min()) -> void;

    /// Tells the tick device that it refused a deadline, if it did since the last time. Called by
    /// whoever reprogrammed, after dropping the lock: the answer is a device swap, which takes
    /// locks of its own and must not run under this one. A caller that has migrated since it
    /// reprogrammed leaves the flag for the next visit to this queue's CPU.
    auto notify_refusal() -> void;

    gktl::Canary m_canary;
    CpuNum m_cpunum;

    Lock<sync::SpinLock> m_lock{lock_class<struct TimerQueueLock>};

    /// The timer whose handler this CPU is executing right now, or null: set by
    /// run_expired_timers() in the critical section that hands the timer out and cleared in the one
    /// that takes it back, so it is non-null exactly while the handler is on this CPU's stack.
    /// cancel() waits on Timer::m_active_cpu instead, which marks ownership from the moment of
    /// unlinking.
    Timer *m_running TA_GUARDED(m_lock);

    /// What the tick device is armed for, as far as this queue knows, so that inserting a later
    /// timer does not reprogram it needlessly: a deadline; INFINITE_TIME for "nothing armed"; or
    /// UNKNOWN_DEADLINE, which a refused programming leaves. It must not name a deadline the device
    /// never took: the next reprogram for that deadline would see nothing to do, and a one-shot CPU
    /// would never be interrupted for it.
    TimePoint<> m_armed_deadline TA_GUARDED(m_lock);

    /// When the running thread's slice ends, or INFINITE_TIME while this CPU runs its idle thread.
    /// Written by set_preemption_deadline() and emptied by run_expired_timers() once it has passed,
    /// both on this CPU; under the lock because reprogram_locked() reads it with the timers.
    TimePoint<> m_preemption_deadline TA_GUARDED(m_lock);

    /// No timer runs sooner than this: the device is not armed for one before it, and a pass that
    /// comes for another reason meanwhile runs none. Set at the end of a pass that ran a
    /// callback, to the end of the pass plus the pass's own length (at most MAX_HOLD_OFF, in the
    /// .cpp), so the thread the callbacks interrupt is left as much time as they took and the pass
    /// uses at most half of the CPU. Timers that fall due meanwhile are late by up to that length,
    /// the price of holding the whole device and not one timer. NO_HOLD_OFF while nothing holds it
    /// back. It leaves the preemption deadline alone: the end of a slice is the thread's own time,
    /// and one interrupt per slice is no storm.
    TimePoint<> m_hold_off_until TA_GUARDED(m_lock);

    /// Raised under the lock by a refused programming and taken, with no lock held, by
    /// notify_refusal(). An atomic because the two are not under the same lock hold, so a thread
    /// and the interrupt that lands in the gap between them see one flag. Both run on this queue's
    /// CPU and the flag publishes nothing to another, so the accesses are relaxed.
    std::atomic<bool> m_refused;

    ClockBase m_bases[static_cast<usize>(ClockId::MaxNumClocks)] TA_GUARDED(m_lock);
};

} // namespace ours::time

#endif // #ifndef OURS_TIME_TIMER_QUEUE_HPP
