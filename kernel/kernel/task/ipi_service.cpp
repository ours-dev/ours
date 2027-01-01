#include <ours/arch/mp.hpp>
#include <ours/assert.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_hotplug_hook.hpp>
#include <ours/init.hpp>
#include <ours/ipi_service.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/scheduler.hpp>

#include <atomic>
#include <new>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>
#include <ustl/collections/intrusive/list.hpp>

namespace ours {
// NOLINTNEXTLINE(readability-identifier-naming): named like every other GKTL_COUNTER in the tree.
GKTL_COUNTER(RESCHED_SENDS, "ipi.resched_sends");

namespace {
    /// One sync_exec() request, as the CPUs being asked see it. It lives on the caller's stack and
    /// is linked into every target's mailbox from there: sync_exec() does not return until
    /// |outstanding| is empty, and a target's last touch is the store that clears its own bit, so
    /// the frame cannot go away under a CPU still reading it. That also makes it allocation-free,
    /// which matters because the first caller may run before there is a heap.
    struct SyncCall {
        IpiService::SyncTask task;
        void *context;

        /// The CPUs that have been asked and have not answered. Cleared a bit
        /// at a time by the targets; the caller spins until it is empty.
        std::atomic<CpuMask> outstanding;
    };

    /// One target CPU's place in that target's queue. Split from SyncCall because an intrusive hook
    /// may be on exactly one list at a time, and one request goes into several CPUs' mailboxes at
    /// once.
    struct SyncSlot {
        SyncCall *call;
        ustl::collections::intrusive::ListMemberHook<> queue_hook;
        USTL_DECLARE_HOOK_OPTION(SyncSlot, queue_hook, QueueListOption);
    };
    USTL_DECLARE_LIST(SyncSlot, SyncSlotList, SyncSlot::QueueListOption);

    /// What a CPU has been asked to run: a queue rather than a single slot, since two CPUs may each
    /// start a sync_exec() naming this one and neither may drop the other's request. The lock is
    /// taken only by a sender for another CPU or by this CPU's own handler, never both from one
    /// CPU, but a sender preempted while holding CPU B's mailbox lock would leave it held by its
    /// own CPU, so it is held with interrupts off on both sides.
    struct Mailbox {
        Lock<sync::SpinLock> lock{lock_class<struct IpiMailboxLock>()};
        SyncSlotList calls TA_GUARDED(lock);
        /// The CPU is offline: a request is counted as done, not queued
        /// (IpiService::close_mailbox()).
        bool closed TA_GUARDED(lock) = false;
    };

    /// Clears |cpu|'s bit in |call|: the CPU has run the task, or will never be asked to. The last
    /// time that CPU's side touches |call|, whose frame may go the instant the final bit clears.
    /// Release, in a CAS loop because std::atomic<CpuMask> has no fetch_and: two CPUs answering at
    /// once would otherwise each store a mask still carrying the other's bit.
    auto answer(SyncCall &call, CpuNum const cpu) -> void {
        auto const others = ~CpuMask::of(cpu);
        auto expected = call.outstanding.load(std::memory_order_relaxed);
        for (;;) {
            auto const desired = expected & others;
            if (call.outstanding.compare_exchange_weak(expected, desired, std::memory_order_release,
                                                       std::memory_order_relaxed)) {
                return;
            }
        }
    }

    using CurrentMailbox = mm::CpuLocal::Current<Mailbox>;
} // namespace

/// Builds every CPU's mailbox. A Mailbox holds a SpinLock and an intrusive list, which is not a
/// valid empty list when merely zeroed (its sentinel must point at itself), and the per-CPU
/// template memory starts zeroed; placement-new over each CPU's copy is how Scheduler::init(),
/// IdlePowerThread::init() and DpcRunner::init() answer the same thing. Every possible CPU is built from
/// the boot CPU, since an AP can take a generic IPI from the moment it enables interrupts and the
/// sender fills the target's mailbox before that.
INIT_CODE
auto IpiService::init() -> void {
    cpu_possible_mask().for_each([](CpuNum cpu) { new (&CurrentMailbox::get(cpu)) Mailbox(); });
}

/// Delegates to the mask form, which drops the calling CPU (a reschedule request for it is a
/// pending-preemption bit, not an interrupt to itself) and inactive CPUs.
auto IpiService::send_resched(CpuNum cpu) -> void {
    send_resched(CpuMask::of(cpu));
}

auto IpiService::send_resched(CpuMask const &mask) -> void {
    auto const local_cpu = mm::CpuLocal::current_cpu();

    // The local CPU is never a target: a reschedule request for this CPU is a pending-preemption
    // bit, not an interrupt to itself, and every caller has already recorded that bit. Inactive
    // CPUs cannot take a reschedule either. What is left, |targets|, gets the IPI.
    auto targets = mask;
    targets.set(local_cpu, false);
    targets &= task::Scheduler::peek_active_mask();

    if (targets.none()) {
        return;
    }

    RESCHED_SENDS.add(1);
    arch_mp_reschedule_mask(targets);
}

auto IpiService::num_resched_sends(CpuNum const cpu) -> u64 {
    return static_cast<u64>(RESCHED_SENDS.get(cpu));
}

auto IpiService::suspend_others() -> void {
    auto targets = Cpu::online_mask();
    targets.set(mm::CpuLocal::current_cpu(), false);
    if (targets.none()) {
        return;
    }

    arch_mp_suspend(targets);

    // Wait for the machine to go quiet, but do not insist. Each CPU clears its own Online bit as
    // the last thing it does, so "quiet" can be observed rather than waited out, and the bound
    // keeps a CPU that cannot answer from taking the caller down with it.
    constexpr auto MAX_SPINS = usize{10'000'000};
    for (auto spin = usize{0}; spin < MAX_SPINS; ++spin) {
        if (Cpu::num_online_cpus() <= 1) {
            return;
        }
        arch::spin_hint();
    }
}

auto IpiService::send_event(CpuNum dest, Event event) -> void {
    arch_mp_send_ipi(dest, event);
}

auto IpiService::send_event(CpuMask const &dests, Event event) -> void {
    arch_mp_send_ipi_mask(dests, event);
}

auto IpiService::sync_exec(CpuMask targets, SyncTask task, void *context) -> void {
    DEBUG_ASSERT(task);
    DEBUG_ASSERT(!arch::irqs_disabled(), "sync_exec() spins on CPUs that answer from interrupts");

    // Interrupts off from asking which CPU this is until this CPU's share has run, for two reasons:
    // the thread stays on this CPU (|self| is served here instead of being interrupted, so a thread
    // moved in between would serve the CPU it moved to, which also gets the IPI, and the CPU it
    // left would never run |task|), and the share runs in the context |task| is promised (the other
    // CPUs run theirs in interrupt handlers with interrupts off, so a task that takes a lock an
    // interrupt handler also takes would deadlock against the first interrupt here). Disabling
    // preemption alone gives the first and not the second. Back on before the wait, which has to
    // take the other CPUs' requests: two CPUs each waiting on the other with interrupts off would
    // wait for ever.
    ::arch::AutoInterruptDisabler no_interrupts;
    auto const self = mm::CpuLocal::current_cpu();
    auto const run_here = targets.test(self);

    // Only CPUs that can take the interrupt: a CPU that is not online has no mailbox worth filling
    // and would never clear its bit, turning the wait below into a hang.
    targets &= Cpu::online_mask();
    targets.set(self, false);

    if (targets.none()) {
        if (run_here) {
            task(context);
        }
        return;
    }

    SyncCall call{.task = task, .context = context, .outstanding = targets};

    // One slot per CPU, on this stack beside the request, indexed by CPU number (MAX_CPU of them:
    // 384 bytes of a kernel stack at sixteen CPUs).
    SyncSlot slots[MAX_CPU]{};

    // One mailbox lock at a time, never two, so two CPUs asking each other cannot build a cycle. A
    // mailbox found closed belongs to a CPU that left the online mask after it was read above: it
    // is answered for here, and not interrupted.
    auto queued = targets;
    targets.for_each([&call, &slots, &queued](CpuNum cpu) {
        slots[cpu].call = &call;

        auto &mailbox = CurrentMailbox::get(cpu);
        Guard<sync::SpinLock, IrqSave> guard{mailbox.lock};
        if (mailbox.closed) {
            answer(call, cpu);
            queued.set(cpu, false);
            return;
        }
        mailbox.calls.push_back(slots[cpu]);
    });

    if (queued.any()) {
        send_event(queued, Event::Generic);
    }

    // The caller's own share, run here rather than sent: a CPU cannot service its own IPI while it
    // is standing in this function.
    if (run_here) {
        task(context);
    }
    no_interrupts.reenable();

    while (call.outstanding.load(std::memory_order_acquire).any()) {
        arch::spin_hint();
    }
}

auto IpiService::handle_generic() -> void {
    auto &mailbox = CurrentMailbox::get();
    auto const self = mm::CpuLocal::current_cpu();

    for (;;) {
        SyncCall *call = nullptr;
        {
            // Interrupts are already off in the handler; IrqSave states the lock's rule here as
            // well (see Mailbox).
            Guard<sync::SpinLock, IrqSave> guard{mailbox.lock};
            if (mailbox.calls.empty()) {
                return;
            }
            // The slot is read out here and not held: it lives on the caller's stack next to the
            // request, and both go away the moment the last bit clears below.
            call = mailbox.calls.front().value().call;
            mailbox.calls.pop_front();
        }

        call->task(call->context);
        answer(*call, self);
    }
}

/// Closed in the same critical section that a sender queues in, so a request is either queued
/// before the close and run here, or finds the mailbox closed. The requests run with the lock held,
/// unlike handle_generic(), because nothing else may queue meanwhile; a task takes no mailbox lock
/// (sync_exec() forbids it to call sync_exec()).
auto IpiService::close_mailbox() -> void {
    DEBUG_ASSERT(arch::irqs_disabled());
    auto &mailbox = CurrentMailbox::get();
    auto const self = mm::CpuLocal::current_cpu();

    Guard<sync::SpinLock, IrqSave> guard{mailbox.lock};
    mailbox.closed = true;
    while (!mailbox.calls.empty()) {
        auto *const call = mailbox.calls.front().value().call;
        mailbox.calls.pop_front();
        call->task(call->context);
        answer(*call, self);
    }
}

auto IpiService::open_mailbox() -> Status {
    DEBUG_ASSERT(arch::irqs_disabled());
    auto &mailbox = CurrentMailbox::get();
    Guard<sync::SpinLock, IrqSave> guard{mailbox.lock};
    mailbox.closed = false;
    return Status::Ok;
}

CPU_HOTPLUG_HOOK(IpiMailbox, ::ours::CpuHotplugLevel::Ipi, &IpiService::close_mailbox,
                 &IpiService::open_mailbox)

} // namespace ours
