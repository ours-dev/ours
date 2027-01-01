/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_IPI_SERVICE_HPP
#define OURS_IPI_SERVICE_HPP 1

#include <ours/cpu_mask.hpp>
#include <ours/ipi_event.hpp>
#include <ours/types.hpp>

namespace ours {
class IpiService {
    using Self = IpiService;

  public:
    using Event = IpiEvent;

    /// A function to run on another CPU with the argument it is given: a plain function pointer and
    /// a `void *`, because the call runs in interrupt context on a CPU that has never seen the
    /// caller's frame.
    using SyncTask = auto (*)(void *context) -> void;

    static auto init() -> void;

    static auto send_resched(CpuNum dest) -> void;

    static auto send_resched(CpuMask const &dest) -> void;

    /// How many times |cpu| has sent reschedule requests.
    ///
    /// Behavior: one for each send, to however many CPUs, a CPU woken by a write to its monitor
    /// word rather than by an interrupt included.
    [[nodiscard]]
    static auto num_resched_sends(CpuNum cpu) -> u64;

    /// Runs |task| on every online CPU in |targets| and returns once all have finished. An IPI
    /// carries only its vector, so the payload lives in the target's mailbox, which this fills in
    /// before sending IrqVec::IpiGeneric.
    ///
    /// The calling CPU, if in |targets|, runs |task| itself with interrupts off, as the others do;
    /// they stay off from finding out which CPU this is until that share is done, so the caller
    /// need not disable preemption.
    ///
    /// Both requirements are asserted:
    ///
    ///   - Interrupts must be enabled: this spins until the targets answer from their interrupt
    ///     handlers, and a caller with interrupts masked could not serve a sync_exec a target is
    ///     itself waiting on.
    ///   - |task| runs in interrupt context, so it must not block or call sync_exec() again. It may
    ///     take a spin lock only if every holder keeps interrupts off while holding it and never
    ///     waits for another CPU meanwhile.
    ///
    /// The request lives on the caller's stack and each target clears its own bit in it once it has
    /// run |task|, so a call allocates nothing.
    static auto sync_exec(CpuMask targets, SyncTask task, void *context) -> void;

    /// Runs whatever sync_exec() has queued for this CPU. This is the body of
    /// the arch generic-IPI handler and has no other caller.
    static auto handle_generic() -> void;

    /// This CPU is going offline: runs what sync_exec() has queued for it, as handle_generic()
    /// would, and closes its mailbox so a later sync_exec() naming it counts it as done instead of
    /// queueing a request nothing would run. On the CPU going offline, with interrupts off, after
    /// it has left the online mask: the Ipi level's CPU hotplug hook (ipi_service.cpp).
    static auto close_mailbox() -> void;

    /// The CPU is back: its mailbox takes requests again. On the CPU coming
    /// back, interrupts off, before it rejoins the online mask: the same
    /// hook's other half.
    static auto open_mailbox() -> Status;

    /// Stops every other online CPU for good (a suspended CPU halts with interrupts masked) and
    /// waits, briefly and without insisting, for them to say they have stopped. For the moment the
    /// machine must stop being a moving target, above all a panic.
    ///
    /// Best effort by construction: it is called where things are already wrong, so it neither
    /// asserts nor reports, and a CPU that is wedged or has interrupts masked longer than the wait
    /// is left behind.
    static auto suspend_others() -> void;

    static auto send_event(CpuNum dest, Event event) -> void;

    static auto send_event(CpuMask const &dests, Event event) -> void;
};
} // namespace ours

#endif // #ifndef OURS_IPI_SERVICE_HPP
