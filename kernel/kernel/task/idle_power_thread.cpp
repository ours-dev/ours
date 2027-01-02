/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/arch/mp.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/ipi_service.hpp>
#include <ours/koid.hpp>
#include <ours/lockdep.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/cpu_hotplug.hpp>
#include <ours/task/idle_power_thread.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer_queue.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>
#include <ktl/name.hpp>
#include <logz4/log.hpp>

// NOLINTNEXTLINE(readability-identifier-naming): named like every other GKTL_COUNTER in the tree.
GKTL_COUNTER(IDLE_HALTS, "idle.halts");

namespace ours::task {
using mm::CpuLocal;

namespace {
    /// This CPU's time halted, as other CPUs read it: the halts that have ended, and when the one
    /// in progress began, so a reader counts the part of it already gone. Written only by its own
    /// CPU, in the idle loop with interrupts off; read by any CPU. The two fields change together,
    /// so a sequence count guards them: the writer makes it odd before it changes them and even
    /// after, and a reader that saw it odd, or saw it change across its reads, reads again. Every
    /// field is an atomic, so a read that loses the race is a retry, never a torn value.
    struct HaltClock {
        std::atomic<u32> sequence;
        /// The halts that have ended, in nanoseconds.
        std::atomic<i64> halted_ns;
        /// When the halt in progress began, in nanoseconds of SteadyClock;
        /// 0 when none is.
        std::atomic<i64> since_ns;
    };

    CPU_LOCAL
    constinit HaltClock HALT_CLOCK{};

    auto ns_of(TimePoint<> const at) -> i64 {
        return static_cast<i64>(Nanoseconds(at.time_since_epoch()).count());
    }

    /// Opens a write: the sequence goes odd, and the release fence keeps the
    /// field stores that follow from being seen before it.
    auto begin_write(HaltClock &clock) -> u32 {
        auto const sequence = clock.sequence.load(std::memory_order_relaxed) + 1;
        clock.sequence.store(sequence, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        return sequence;
    }

    /// Closes it: the sequence goes even, published after the field stores.
    auto end_write(HaltClock &clock, u32 const sequence) -> void {
        clock.sequence.store(sequence + 1, std::memory_order_release);
    }

    /// Records that a halt begins now, and answers when that is.
    auto start_halt() -> TimePoint<> {
        auto &clock = CpuLocal::access(HALT_CLOCK);
        auto const now = time::SteadyClock::now();
        auto const sequence = begin_write(clock);
        clock.since_ns.store(ns_of(now), std::memory_order_relaxed);
        end_write(clock, sequence);
        return now;
    }

    /// Records that the halt has ended, and answers how long it lasted.
    auto end_halt() -> Duration {
        auto &clock = CpuLocal::access(HALT_CLOCK);
        auto const sequence = begin_write(clock);
        auto const since = clock.since_ns.load(std::memory_order_relaxed);
        auto const halted = clock.halted_ns.load(std::memory_order_relaxed);
        auto const lasted = ns_of(time::SteadyClock::now()) - since;
        clock.halted_ns.store(halted + lasted, std::memory_order_relaxed);
        clock.since_ns.store(0, std::memory_order_relaxed);
        end_write(clock, sequence);
        return Nanoseconds(lasted);
    }

    /// How long from |now| until this CPU's device is due to wake it:
    /// Duration::max() when nothing is due, zero when the deadline has passed
    /// or is not known (TimerQueue::armed_deadline()).
    auto until_next_deadline(TimePoint<> const now) -> Duration {
        auto const deadline = time::TimerQueue::get().armed_deadline();
        if (deadline == INFINITE_TIME) {
            return Duration::max();
        }
        if (deadline <= now) {
            return Duration::zero();
        }
        return Duration(deadline - now);
    }
} // namespace

auto IdlePowerThread::num_halts(CpuNum const cpu) -> u64 {
    return static_cast<u64>(IDLE_HALTS.get(cpu));
}

auto IdlePowerThread::halted_time(CpuNum const cpu, TimePoint<> const now) -> Duration {
    // The acquire load of the sequence orders the field loads after it, and the
    // acquire fence orders them before the second load of the sequence: if both
    // loads see the same even count, no write overlapped the reads.
    auto const &clock = CpuLocal::access(HALT_CLOCK, cpu);
    for (;;) {
        auto const before = clock.sequence.load(std::memory_order_acquire);
        if ((before & 1) != 0) {
            arch::spin_hint();
            continue;
        }
        auto const halted = clock.halted_ns.load(std::memory_order_relaxed);
        auto const since = clock.since_ns.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (clock.sequence.load(std::memory_order_relaxed) != before) {
            continue;
        }
        auto const at = ns_of(now);
        auto in_progress = i64{0};
        if (since != 0 && at > since) {
            in_progress = at - since;
        }
        return Nanoseconds(halted + in_progress);
    }
}

CPU_LOCAL_OBJECT(IdlePowerThread, IdlePowerThread::PER_CPU, cpu);

// Ordered as the members are declared (-Wreorder).
IdlePowerThread::IdlePowerThread(CpuNum const cpu)
    : m_states({.current = State::Booting, .target = State::Running})
    , m_cpu(cpu)
    , m_arch()
    , m_thread()
    , m_transitioned()
    , m_halted(false)
    , m_last_halt() {}

auto IdlePowerThread::init() -> void {
    // Where the boot CPU's idler comes in, switched to by Thread::Current::become_idle(). A
    // started CPU's is on its stack already and calls run() itself. Neither comes through the
    // scheduler, so there is no switch to complete and no entry point to call.
    constexpr auto ENTER = [] [[noreturn]]
                           () -> void { Current::run(); };

    char buffer[24];
    auto const name = ktl::format_name(buffer, "Idle/{}", m_cpu);

    // Pinned to |m_cpu|: there is one idle thread per CPU, and selection names only active or
    // online CPUs, which the secondaries are not yet.
    [[maybe_unused]]
    auto const status =
        Thread::spawn_etc(KoIdGenerator::generate(), name, nullptr, nullptr,
                          BaseProfile(IDLE_PRIORITY), ENTER, m_thread.data(), m_cpu);
    DEBUG_ASSERT(Status::Ok == status, "Failed to initialize idler[{}]", m_cpu);

    m_thread->set_state_running();
    // Its CPU is not ready to switch away from it before run(), which ends this.
    m_thread->preemption_state().disable_preemption();

    m_thread->mark_idle();
    // No CPU runs the thread yet, so the lock orders nothing; it is taken because the flag setter
    // requires it.
    {
        Guard guard{m_thread->get_pi_lock(), IrqSave};
        m_thread->set_flag_nofree();
    }
}

auto IdlePowerThread::run() -> void {
    DEBUG_ASSERT(Thread::Current::get() == &thread() && arch::irqs_disabled());

    Scheduler::set_idling(true);
    // Threads may have been queued here before this CPU could run them: the end of the disable
    // below picks again.
    RescheduleRequest::raise();
    arch::local_irq_enable();
    thread().preemption_state().enable_preemption();

    // Running from here on: while the state is Booting, transition() answers BadState, so the CPU
    // could not be taken offline.
    m_states.store({.current = State::Running, .target = State::Running},
                   std::memory_order_release);
    loop();
}

auto IdlePowerThread::loop() -> void {
    auto &scheduler = Scheduler::current();
    for (;;) {
        // Whether there is work is decided with interrupts off, so a wakeup cannot land between the
        // check and the halt and be slept through: idle() re-enables interrupts only as part of the
        // halt itself (`sti; hlt` or `sti; mwait`), which a pending interrupt or a waker's write
        // (ArchIdlePowerThread::wake()) ends.
        {
            arch::AutoInterruptDisabler irq_disabler;
            // Before anything else: the scheduler switched here because a transition is due,
            // runnable threads or not. The only one a running CPU can be asked for is Offline.
            // Withdrawn before the claim, it leaves nothing to do here.
            if (has_pending_transition() &&
                claim({.current = State::Running, .target = State::Offline}, State::Leaving)) {
                go_offline_and_halt();
            }
            // Preemption off from the look at the queue to the end of the halt, so that nothing
            // switches away in between:
            //
            //   - before the halt, what was seen here would go stale. A pending transition brings
            //     this thread back with threads still queued, and it would halt on them, the
            //     interrupt that announced the request already taken. A preemption asked for
            //     before the halt comes with an interrupt or a write to the monitored word
            //     (ArchIdlePowerThread::wake()), and either ends the halt at once;
            //   - on the way out of it, the time read would be the end of whatever ran next, not
            //     the halt's.
            //
            // A preemption asked for meanwhile is taken as this goes, after the count.
            AutoPreemptDisabler const no_preemption;
            // Before halting, pull a thread waiting behind another on a busier CPU. A CPU enters
            // here when going idle, returning online (come_back()), or woken from a halt.
            if (!scheduler.num_runnable() && 0 == scheduler.balance(BalanceMode::Idle)) {
                auto const now = start_halt();
                m_arch.idle(m_last_halt, until_next_deadline(now));
                m_last_halt = end_halt();
                IDLE_HALTS.add(1);
                continue;
            }
        }

        // Something is runnable. Outside the scope above, since Thread::Current::reschedule() only
        // records a request while interrupts or preemption are off; we are back here when it is our
        // turn again.
        Thread::Current::reschedule();
    }
}

auto IdlePowerThread::claim(StateMachine asked, State const on_the_way) -> bool {
    return m_states.compare_exchange_strong(asked, {.current = on_the_way, .target = asked.target},
                                            std::memory_order_acq_rel, std::memory_order_acquire);
}

auto IdlePowerThread::transition(State const target, time::Deadline const deadline) -> Status {
    DEBUG_ASSERT(target == State::Offline || target == State::Running);
    auto const states = m_states.load(std::memory_order_acquire);
    if (states.current == State::Booting || states.current != states.target) {
        return Status::BadState;
    }
    if (states.current == target) {
        return Status::Ok;
    }

    auto const asked = StateMachine{.current = states.current, .target = target};
    m_transitioned.unsignal();
    m_states.store(asked, std::memory_order_release);
    if (target == State::Offline) {
        // An IPI to any other CPU; on its own CPU the caller is about to
        // block in the wait below, which reschedules there anyway.
        IpiService::send_resched(CpuMask::of(m_cpu));
    } else {
        // Raised again only by a halt after this start: going offline, or
        // arriving after the start is withdrawn.
        m_halted.store(false, std::memory_order_relaxed);
        if (auto const started = arch_activate_cpu(m_cpu); started != Status::Ok) {
            m_states.store(states, std::memory_order_release);
            return started;
        }
    }

    auto answer = m_transitioned.wait(deadline, Interruptible::No);
    if (answer == Status::TimeOut) {
        // The CPU and the caller race at |deadline|: one CAS decides whether the CPU claimed the
        // transition or the caller withdrew it.
        auto withdrawn = asked;
        if (m_states.compare_exchange_strong(withdrawn, states, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
            return Status::TimeOut;
        }
        answer = m_transitioned.wait();
    }
    if (answer != Status::Ok) {
        // A hook failed as the CPU came back, and the CPU is on its way to halting. The next start
        // resets it, which must not catch it with a lock held.
        while (!has_halted()) {
            arch::spin_hint();
        }
    }
    return answer;
}

auto IdlePowerThread::go_offline_and_halt() -> void {
    DEBUG_ASSERT(arch::irqs_disabled());
    DEBUG_ASSERT(Cpu::id() == m_cpu);

    // Hold preemption off across offline hooks and m_transitioned.signal(), then release the
    // count before arch_cpu_halt_offline() (which never returns) so the count is zero when this
    // IdlePowerThread resumes in come_back(). Interrupts stay off so releasing the count never
    // preempts here.
    {
        AutoPreemptDisabler const no_preemption;

        // Drain queued work, leave the online mask before running subsystem offline hooks, and set
        // m_halted last so the controller never sends INIT while this CPU still holds a lock.
        Scheduler::deactivate();
        Cpu::set_state(Cpu::State::Online, false);
        run_offline_hooks();
        m_states.store({.current = State::Offline, .target = State::Offline},
                       std::memory_order_release);
        log::info("CPU[{}] is offline", m_cpu);
        m_transitioned.signal();
    }
    arch_cpu_halt_offline(m_halted);
}

auto IdlePowerThread::come_back() -> void {
    DEBUG_ASSERT(arch::irqs_disabled());
    DEBUG_ASSERT(Cpu::id() == m_cpu);

    // Claim before touching hooks: a withdrawn start halts offline without taking any lock.
    if (!claim({.current = State::Offline, .target = State::Running}, State::Booting)) {
        arch_cpu_halt_offline(m_halted);
    }
    auto online_status = Status::Ok;
    {
        AutoPreemptDisabler const no_preemption;
        online_status = run_online_hooks();
        if (online_status != Status::Ok) {
            m_states.store({.current = State::Offline, .target = State::Offline},
                           std::memory_order_release);
            m_transitioned.signal(online_status);
        } else {
            Cpu::set_state(Cpu::State::Online, true);
            Scheduler::reactivate();
            m_states.store({.current = State::Running, .target = State::Running},
                           std::memory_order_release);
            log::info("CPU[{}] is online", m_cpu);
            m_transitioned.signal();
        }
    }
    if (online_status != Status::Ok) {
        arch_cpu_halt_offline(m_halted);
    }

    arch::local_irq_enable();
    loop();
}

} // namespace ours::task
