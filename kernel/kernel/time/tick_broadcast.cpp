#include <ours/cpu.hpp>
#include <ours/ipi_service.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/tick_broadcast.hpp>
#include <ours/time/tick_device.hpp>
#include <ours/time/timer_queue.hpp>

#include <algorithm>

#include <gktl/counter.hpp>
#include <logz4/log.hpp>

// NOLINTNEXTLINE(readability-identifier-naming): named like every other GKTL_COUNTER in the tree.
GKTL_COUNTER(TICK_BROADCAST_PROGRAM_REFUSED, "tick.broadcast.program_refused");
// NOLINTNEXTLINE(readability-identifier-naming): as above.
GKTL_COUNTER(TICK_BROADCAST_IPI_SENT, "tick.broadcast.ipi_sent");

namespace ours::time {
namespace {
    /// The HPET is the only device that can be a group today, and a second is
    /// the PIT, which cannot while the HPET holds the legacy timer line. Two
    /// leaves room for a second HPET channel.
    constexpr usize MAX_GROUPS = 2;

    // NOLINTNEXTLINE(readability-identifier-naming): UPPER_CASE, as every namespace-scope object.
    lockdep::Lock<sync::SpinLock> GROUPS_LOCK{lockdep::lock_class<struct TickBroadcastGroupsLock>};
    // NOLINTNEXTLINE(readability-identifier-naming): as above.
    TickBroadcast GROUPS[MAX_GROUPS];
} // namespace

TickBroadcast::TickBroadcast() : m_device(nullptr), m_members(), m_armed(UNKNOWN_DEADLINE) {
    for (auto &deadline: m_deadlines) {
        deadline = INFINITE_TIME;
    }
}

auto TickBroadcast::for_device(ClockEventDevice &device) -> Self * {
    Guard guard{GROUPS_LOCK, IrqSave};

    Self *unused = nullptr;
    for (auto &group: GROUPS) {
        if (group.m_device == &device) {
            return &group;
        }
        if (group.m_device == nullptr && unused == nullptr) {
            unused = &group;
        }
    }
    if (unused == nullptr) {
        return nullptr;
    }
    // Before the pointer leaves: anything that has it has a device.
    unused->m_device = &device;
    return unused;
}

auto TickBroadcast::has_member(CpuNum cpu) -> bool {
    Guard guard{m_lock, IrqSave};
    return m_members.test(cpu);
}

auto TickBroadcast::join(CpuNum cpu) -> Status {
    DEBUG_ASSERT(cpu < MAX_CPU);

    Guard guard{m_lock, IrqSave};
    if (m_members.none()) {
        // Install the group's handler while the device is detached; ClockEventDevice's leaf lock
        // makes cross-CPU replacement/detachment tear-free.
        DEBUG_ASSERT(!m_device->has_event_handler(),
                     "{} has an owner other than its broadcast group", m_device->name());
        m_device->set_event_handler({.fn = &on_device_event_thunk, .ctx = this});

        auto _ = m_device->switch_mode(ClockEventDevice::Mode::Shutdown);
        auto const status = m_device->switch_mode(ClockEventDevice::Mode::Oneshot);
        if (Status::Ok != status) {
            m_device->clear_event_handler();
            return status;
        }
        m_armed = UNKNOWN_DEADLINE;
    }

    m_members.set(cpu, true);
    m_deadlines[cpu] = INFINITE_TIME;
    return Status::Ok;
}

auto TickBroadcast::leave(CpuNum cpu) -> void {
    Guard guard{m_lock, IrqSave};
    if (!m_members.test(cpu)) {
        return;
    }

    m_members.set(cpu, false);
    m_deadlines[cpu] = INFINITE_TIME;
    if (m_members.none()) {
        // Detach both the hardware mode and the handler. ClockEventDevice::handle_event() copies
        // the `{fn, ctx}` pair and drops its leaf lock before invoking `on_device_event()`, so
        // clearing the handler here is safe even when `leave()` runs from inside an active
        // callback (e.g. a refused re-arm) or concurrently with an IRQ on another CPU.
        auto _ = m_device->switch_mode(ClockEventDevice::Mode::Detached);
        m_device->clear_event_handler();
        m_armed = UNKNOWN_DEADLINE;
        return;
    }

    // Counted if the device refused; a leaver has no use for the answer.
    auto _ = rearm_locked();
}

auto TickBroadcast::set_deadline(CpuNum cpu, TimePoint<> deadline) -> Status {
    Guard guard{m_lock, IrqSave};
    DEBUG_ASSERT(m_members.test(cpu), "CPU[{}] set a deadline on a broadcast group it is not in",
                 cpu);

    m_deadlines[cpu] = deadline;
    return rearm_locked();
}

auto TickBroadcast::rearm_locked() -> Status {
    TimePoint<> earliest = INFINITE_TIME;
    for (CpuNum cpu = 0; cpu < MAX_CPU; ++cpu) {
        if (m_members.test(cpu)) {
            earliest = std::min(earliest, m_deadlines[cpu]);
        }
    }
    if (earliest == m_armed) {
        return Status::Ok;
    }

    auto const status = m_device->arm_or_park(earliest);
    if (Status::Ok != status) {
        // Forgotten, as TimerQueue forgets what its device refused, so that
        // the next call tries again. A member that asked for this arming
        // meets the refusal in its own queue; the handler, which asks on the
        // members' behalf, tells them (on_device_event()).
        m_armed = UNKNOWN_DEADLINE;
        TICK_BROADCAST_PROGRAM_REFUSED.add(1);
        return status;
    }
    m_armed = earliest;
    return Status::Ok;
}

/// Runs in the device's interrupt, on whichever CPU its line is routed to,
/// which need not be a member.
///
/// The members whose deadline has come are taken out of the group's books
/// first, under the lock, and the device is re-armed for the rest before any
/// queue runs: a queue can take a long time, and the other members' deadlines
/// should not wait behind it. Each due member puts itself back when its queue
/// ends with set_deadline().
///
/// When the device refuses that re-arming, every member is told, not only the
/// due ones. No member's queue asked for it, so none of them would otherwise
/// learn of the refusal: they have no interrupt left to run their queues with,
/// and each would find out only at the next deadline it set, which it will
/// never reach. The IPI makes each run its queue and arm the device again
/// through set_deadline(), which the device refuses in turn, and that is the
/// path that moves a CPU to another device (TickDevice::on_device_refused()).
/// No IPI is sent for that refusal, so this does not repeat.
auto TickBroadcast::on_device_event_thunk(void *const ctx) -> void {
    static_cast<TickBroadcast *>(ctx)->on_device_event();
}

auto TickBroadcast::on_device_event() -> void {
    CpuMask due;
    {
        Guard guard{m_lock, IrqSave};
        auto const now = SteadyClock::now();

        m_armed = INFINITE_TIME;
        for (CpuNum cpu = 0; cpu < MAX_CPU; ++cpu) {
            if (m_members.test(cpu) && m_deadlines[cpu] <= now) {
                due.set(cpu, true);
                m_deadlines[cpu] = INFINITE_TIME;
            }
        }
        if (Status::Ok != rearm_locked()) {
            for (CpuNum cpu = 0; cpu < MAX_CPU; ++cpu) {
                if (m_members.test(cpu)) {
                    due.set(cpu, true);
                }
            }
        }
    }

    auto const self = Cpu::id();
    for (CpuNum cpu = 0; cpu < MAX_CPU; ++cpu) {
        if (due.test(cpu) && cpu != self) {
            IpiService::send_event(cpu, IpiEvent::Timer);
            TICK_BROADCAST_IPI_SENT.add(1);
        }
    }
    if (due.test(self)) {
        TimerQueue::get().run_expired_timers();
    }
}

auto TickBroadcast::num_ipis_sent() -> usize {
    return static_cast<usize>(TICK_BROADCAST_IPI_SENT.sum_across_all_cpus());
}

auto TickBroadcast::num_refused_programs() -> usize {
    return static_cast<usize>(TICK_BROADCAST_PROGRAM_REFUSED.sum_across_all_cpus());
}

auto TickBroadcast::handle_ipi() -> void {
    TimerQueue::get().run_expired_timers();
}

} // namespace ours::time
