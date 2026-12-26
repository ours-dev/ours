/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_ARCH_IDLE_POWER_THREAD_HPP
#define OURS_ARCH_IDLE_POWER_THREAD_HPP 1

#include <ours/chrono.hpp>
#include <ours/types.hpp>

namespace ours {
/// Architecture-specific CPU idle wait and monitor-word wakeup primitive.
class ArchIdlePowerThread {
    using Self = ArchIdlePowerThread;

  public:
    /// Waits with interrupts enabled until an interrupt or a monitor-word write arrives.
    ///
    /// Behavior: under MWAIT, selects the target C-state from |last_idle| and |until_deadline|
    /// (Duration::max() when no timer is due). Interrupts remain enabled on return.
    auto idle(Duration last_idle, Duration until_deadline) -> void;

    /// Wakes |cpu| if it is waiting on its monitor word in idle().
    ///
    /// Returns:
    ///   - true: |cpu| was woken by writing its monitor word and needs no reschedule IPI.
    ///   - false: |cpu| lacks MWAIT or was not waiting on its monitor word.
    static auto wake(CpuNum cpu) -> bool;

    /// Populates the shared idle-state table from the boot CPU's CPUID leaves.
    ///
    /// Pre:
    ///   - Called once on the boot CPU before any secondary CPU starts.
    static auto find_states() -> void;

    /// Whether idle() waits in MWAIT rather than HLT.
    [[nodiscard]]
    static auto waits_in_mwait() -> bool;

    /// The number of MWAIT waits on |cpu| ended by a monitor-word write since boot.
    [[nodiscard]]
    static auto num_monitor_wakes(CpuNum cpu) -> u64;
};

} // namespace ours

#endif // #ifndef OURS_ARCH_IDLE_POWER_THREAD_HPP
