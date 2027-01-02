/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/ipi_service.hpp>
#include <ours/task/preemption_state.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer_queue.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>

namespace ours::task {
auto PreemptionState::set_timeslice_extension(Duration const duration) -> bool {
    if (duration <= Duration::zero()) {
        cancel_timeslice_extension();
        return false;
    }

    // Interrupts stay off across updating the window so an interrupt handler never observes a
    // half-replaced extension.
    arch::AutoInterruptDisabler const no_interrupts;
    m_extension_active.store(false, std::memory_order_relaxed);
    m_extension_length = duration;
    m_extension_end = INFINITE_TIME;
    m_extension_active.store(true, std::memory_order_release);
    return true;
}

auto PreemptionState::cancel_timeslice_extension() -> void {
    m_extension_active.store(false, std::memory_order_release);
    preempt_if_due();
}

auto PreemptionState::is_extension_holding() -> bool {
    arch::AutoInterruptDisabler const no_interrupts;
    if (!m_extension_active.load(std::memory_order_relaxed)) {
        return false;
    }
    auto const now = time::SteadyClock::now();
    if (m_extension_end == INFINITE_TIME) {
        m_extension_end = now + m_extension_length;
    }
    if (now >= m_extension_end) {
        m_extension_active.store(false, std::memory_order_release);
        return false;
    }
    // In place of the pick's own deadline, which could only ask once more for what is asked.
    time::TimerQueue::get().set_preemption_deadline(m_extension_end, now);
    return true;
}

auto PreemptionState::preempt() -> void {
    Thread::Current::preempt();
}

auto PreemptionState::request_remote(CpuMask const &cpus) -> void {
    DEBUG_ASSERT(!cpus.test(mm::CpuLocal::current_cpu()), "a CPU sends itself a reschedule IPI");
    if (eager_resched_disabled_count() == 0) {
        IpiService::send_resched(cpus);
        return;
    }
    m_pending_remote.fetch_or(cpus.to_u64(), std::memory_order_relaxed);
}

auto PreemptionState::flush_pending_remote_slow() -> void {
    // Empty if an interrupt has sent them since the caller looked.
    if (auto const cpus = m_pending_remote.exchange(0, std::memory_order_relaxed); cpus != 0) {
        IpiService::send_resched(CpuMask{cpus});
    }
}
} // namespace ours::task
