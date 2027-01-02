/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TIME_TICK_SCHED_HPP
#define OURS_TIME_TICK_SCHED_HPP 1

#include <ours/chrono.hpp>
#include <ours/mm/cpu_local.hpp>

#include <atomic>

#include <gktl/canary.hpp>
#include <ustl/collections/intrusive/list.hpp>

namespace ours::time {
/// What a tick means on this CPU, separated from where it comes from. A tick does not drive the
/// scheduler: a slice ends at the CPU's preemption deadline, a slot in its timer queue
/// (TimerQueue::set_preemption_deadline()). What is left is the timer queue itself, when the tick
/// is what drives it: on_tick() runs the local timers that have expired, the preemption deadline
/// among them. Who calls it depends on how this CPU's tick device is run (TickDevice):
///
/// * Periodic: the device fires every 1/HZ and its periodic handler
/// (TickDevice::handle_periodic_event) calls on_tick() directly. Nothing is armed; on_tick() is the
/// only thing that looks at the timer queue, and a slice ends at the first tick past its deadline.
///
/// * Oneshot: there is no tick. The device is armed only for the next deadline the timer queue
/// knows about, the preemption deadline included, and its interrupt runs the queue
/// (TickDevice::handle_oneshot_event()). on_tick() is not called, jiffies stand still, and an idle
/// CPU is woken by its own timers alone.
///
/// Whether the scheduler exists is kept here and nowhere else (start()). Ticks arrive before it
/// does (the PIT is enrolled at InitLevel::IrqDevices and the local APIC calibrates itself by counting them), and
/// until start() on_tick() does nothing with them, since there is no thread to preempt until
/// task::init() has run.
class TickSched {
    using Self = TickSched;

  public:
    TickSched();

    ~TickSched() = default;

    /// This CPU's, or |cpu|'s.
    FORCE_INLINE
    static auto get() -> Self & {
        return PER_CPU.get();
    }
    FORCE_INLINE
    static auto get(CpuNum const cpu) -> Self & {
        return PER_CPU.get(cpu);
    }
    static mm::CpuLocal::Object<Self> PER_CPU;

    /// This CPU's scheduler exists: from now on a tick is handed to it. It only publishes that
    /// fact, so it may be called for any CPU from any CPU, as the start hook does for all of them
    /// from the boot CPU.
    auto start() -> void;

    /// One tick on this CPU, at the time given. Called from interrupt
    /// context, by the tick device's periodic handler.
    auto on_tick(TimePoint<> now) -> void;

    /// Whether the scheduler has been told to expect ticks.
    [[nodiscard]]
    FORCE_INLINE
    auto is_started() const -> bool {
        return m_started.load(std::memory_order_acquire);
    }

  private:
    gktl::Canary m_canary;
    /// Set once, by start(), and read by this CPU's ticks. The release store publishes the
    /// scheduler task::init() built; the acquire load in a tick makes it safe to hand the tick to
    /// it.
    std::atomic<bool> m_started;
};

} // namespace ours::time

#endif // #ifndef OURS_TIME_TICK_SCHED_HPP
