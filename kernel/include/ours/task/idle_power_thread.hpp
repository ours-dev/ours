/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_IDLE_POWER_THREAD_HPP
#define OURS_TASK_IDLE_POWER_THREAD_HPP 1

#include <ours/arch/idle_power_thread.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/thread.hpp>

#include <atomic>

#include <ustl/lazy_init.hpp>

namespace ours::task {
/// Per-CPU idle execution loop and CPU power-transition state machine.
class IdlePowerThread {
    using Self = IdlePowerThread;

  public:
    class Current;

    /// Where the CPU stands in its power lifecycle.
    enum class State : u8 {
        /// On the way to Running at boot or after a hotplug restart claims its return.
        Booting,
        Running,
        /// On the way to Offline after the idle loop claims an offline request.
        Leaving,
        Offline,
        Suspend,
    };

    /// One for each CPU. Public for CPU_LOCAL_OBJECT, which defines it; the rest goes through
    /// Current.
    static mm::CpuLocal::Object<IdlePowerThread> PER_CPU;

    explicit IdlePowerThread(CpuNum cpu);
    ~IdlePowerThread() = default;

    /// Spawns this CPU's idle thread, which need not be the CPU running this: the boot CPU does it
    /// for every possible CPU during task::init().
    auto init() -> void;

    /// Turns interrupts and preemption on, marks the booted CPU Running and enters its idle loop.
    ///
    /// Behavior: the threads queued on this CPU meanwhile run first. A CPU returning from Offline
    /// enters through come_back() instead.
    ///
    /// Pre:
    ///   - Called on this CPU by its idle thread, at the top of its stack, with interrupts off.
    [[noreturn]]
    auto run() -> void;

    /// Moves this CPU to |target| and waits until completion or |deadline|.
    ///
    /// Behavior: Offline makes the scheduler run this thread immediately to drain movable threads,
    /// leave the active and online masks, run offline hooks, and halt. Running restarts the CPU
    /// through come_back(). An unclaimed transition is withdrawn at |deadline|; a claimed one runs
    /// to completion without a deadline.
    ///
    /// Returns:
    ///   - Status::Ok: the CPU reached |target|.
    ///   - Status::BadState: the CPU is still booting or another transition is in flight.
    ///   - Status::TimeOut: the transition was not claimed before |deadline| and was withdrawn.
    ///   - any other, for Running: what the online hook that failed answered; the CPU has halted
    ///     again, Offline.
    [[nodiscard]]
    auto transition(State target, time::Deadline deadline) -> Status;

    /// Whether a power transition has been requested and not yet completed.
    [[nodiscard]]
    auto has_pending_transition() const -> bool {
        auto const states = m_states.load(std::memory_order_acquire);
        return states.current != State::Booting && states.current != states.target;
    }

    /// The CPU's current power state.
    [[nodiscard]]
    auto state() const -> State {
        return m_states.load(std::memory_order_acquire).current;
    }

    /// The number of idle halts completed on |cpu| since boot.
    [[nodiscard]]
    static auto num_halts(CpuNum cpu) -> u64;

    /// The total duration |cpu| has spent halted up to |at|, including any halt in progress.
    [[nodiscard]]
    static auto halted_time(CpuNum cpu, TimePoint<> at) -> Duration;

    /// Whether the CPU has entered its offline halt since its last start.
    [[nodiscard]]
    auto has_halted() const -> bool {
        return m_halted.load(std::memory_order_acquire);
    }

    /// Resumes an offline CPU on its idle stack and re-enters the idle loop.
    ///
    /// Behavior: runs the online hooks, and halts offline again if one fails. Halts at once,
    /// without taking a lock, if transition() withdrew the start.
    ///
    /// Pre:
    ///   - Called on this CPU on its idle stack with interrupts disabled.
    [[noreturn]]
    auto come_back() -> void;

    /// The underlying kernel thread that executes this CPU's idle loop.
    FORCE_INLINE
    auto thread() -> Thread & {
        return *m_thread;
    }

  private:
    struct alignas(2) StateMachine {
        State current;
        State target;
    };

    /// Claims |asked| by moving current to |on_the_way| while preserving target; returns false if
    /// transition() withdrew |asked| first.
    auto claim(StateMachine asked, State on_the_way) -> bool;

    /// Runs queued work, services offline transitions, and halts when idle.
    ///
    /// Pre:
    ///   - Running was stored before this CPU could be asked to go offline.
    [[noreturn]]
    auto loop() -> void;

    /// Takes the CPU offline and halts it after loop() has claimed the transition.
    [[noreturn]]
    auto go_offline_and_halt() -> void;

    std::atomic<StateMachine> m_states;
    CpuNum m_cpu;
    ArchIdlePowerThread m_arch;
    ustl::LazyInit<Thread> m_thread;

    /// Signalled by this CPU each time it finishes a transition; unsignalled
    /// by transition() before it asks for the next.
    sync::Event m_transitioned;

    /// See has_halted(). Set by arch_cpu_halt_offline(), cleared by
    /// transition() before it starts the CPU.
    std::atomic<bool> m_halted;

    /// How long this CPU's last halt lasted: the idle governor's guess at the
    /// next one. Only this CPU's idle loop touches it.
    Duration m_last_halt;
};

/// This CPU's idle power thread, and any CPU's. Every possible CPU has one from CpuLocal::init()
/// on, and its thread from task::init() on.
class IdlePowerThread::Current {
  public:
    FORCE_INLINE
    static auto get() -> IdlePowerThread & {
        return PER_CPU.get();
    }

    FORCE_INLINE
    static auto get(CpuNum const cpu) -> IdlePowerThread & {
        return PER_CPU.get(cpu);
    }

    [[noreturn]]
    FORCE_INLINE
    static auto run() -> void {
        get().run();
    }
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_IDLE_POWER_THREAD_HPP
