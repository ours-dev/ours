#include <ours/ipi_event.hpp>
#include <ours/ipi_service.hpp>
#include <ours/task/preemption_state.hpp>
#include <ours/task/thread.hpp>

#include <atomic>

namespace ours::task {
auto PreemptionState::set_timeslice_extension(Duration duration) -> bool {
    if (duration <= Duration::zero()) {
        cancel_timeslice_extension();
        return false;
    }

    m_timeslice_extension.store(duration, std::memory_order_relaxed);
    m_counter |= TIMESLICE_EXT_BIT;
    return true;
}

auto PreemptionState::cancel_timeslice_extension() -> void {
    m_counter &= ~TIMESLICE_EXT_BIT;
    m_timeslice_extension.store(Duration::zero(), std::memory_order_relaxed);
}

auto PreemptionState::flush_pending_local() -> void {
    if (take_pending_local()) {
        Thread::Current::preempt();
    }
}

auto PreemptionState::flush_pending_remote_slow() -> void {
    // Atomically clear remote bits while keeping any local bit intact for flush_pending_local().
    auto const local_bit = u64{1} << mm::CpuLocal::current_cpu();
    auto const old = m_pendings.fetch_and(local_bit, std::memory_order_relaxed);
    auto const remote_bits = old & ~local_bit;
    if (remote_bits == 0) {
        return;
    }

    IpiService::send_resched(CpuMask{remote_bits});
}

auto PreemptionState::flush_pending() -> void {
    flush_pending_remote();

    flush_pending_local();
}

} // namespace ours::task