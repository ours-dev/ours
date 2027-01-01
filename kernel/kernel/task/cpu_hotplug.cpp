/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/arch/mp.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_hotplug_hook.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/dpc.hpp>
#include <ours/lockdep.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/cpu_hotplug.hpp>
#include <ours/task/idle_power_thread.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/clock_source.hpp>
#include <ours/time/timer_queue.hpp>

#include <span>

#include <arch/spin_hint.hpp>
#include <logz4/log.hpp>

namespace ours::task {
namespace {
    /// One CPU goes offline or comes back at a time: each step below
    /// assumes the CPU stays as the step before left it.
    lockdep::Lock<sync::Mutex> HOTPLUG_LOCK{lockdep::lock_class<struct CpuHotplugLock>()};

#ifdef CONFIG_CPU_HOTPLUG
    /// How long a CPU started again is given to arrive: far longer than it takes, and short enough
    /// that one that never will does not hang the caller (x86_bring_aps() bounds its wait at boot
    /// likewise).
    constexpr auto COMING_BACK_WITHIN = Seconds(1);
#endif // #ifdef CONFIG_CPU_HOTPLUG

    /// The registered hooks, as the linker collected them
    /// (ours/cpu_hotplug_hook.hpp).
    // NOLINTBEGIN(readability-identifier-naming): linker-script symbols.
    extern "C" CpuHotplugHook const
        CPU_HOTPLUG_HOOKS_START[] LINK_NAME("__cpu_hotplug_hooks_start");
    extern "C" CpuHotplugHook const CPU_HOTPLUG_HOOKS_END[] LINK_NAME("__cpu_hotplug_hooks_end");
    // NOLINTEND(readability-identifier-naming)

    auto hooks() -> std::span<CpuHotplugHook const> {
        return {CPU_HOTPLUG_HOOKS_START, CPU_HOTPLUG_HOOKS_END};
    }

    auto is_possible(CpuNum const cpu) -> bool {
        return cpu < MAX_CPU && cpu_possible_mask().test(cpu);
    }

#ifdef CONFIG_CPU_HOTPLUG
    /// Moves what is queued on |cpu|, which is offline, to the calling CPU.
    auto take_over_queues(CpuNum const cpu) -> void {
        time::TimerQueue::take_over_from(cpu);
        DpcRunner::take_over_from(cpu);
    }
#endif // #ifdef CONFIG_CPU_HOTPLUG
} // namespace

/// The workers first: none of the CPU's own threads may be left to wake
/// there once it is gone, and they are the only ones it has besides its idle
/// thread. Its timers and Dpcs last, once it has stopped and nothing on it
/// can touch its queues. Up to there every step can be undone: stop_workers()
/// leaves all of them or none, and the CPU either goes or stays as it was.
auto take_cpu_offline(CpuNum const cpu, [[maybe_unused]] time::Deadline const deadline) -> Status {
    if (!is_possible(cpu)) {
        return Status::InvArgs;
    }
#ifndef CONFIG_CPU_HOTPLUG
    return Status::NotSupported;
#else

    Guard<sync::Mutex> guard{HOTPLUG_LOCK};
    if (cpu == time::ClockSource::Default::cpunum()) {
        return Status::NotSupported;
    }
    if (!Cpu::is_online(cpu)) {
        return Status::BadState;
    }
    auto others = Scheduler::peek_active_mask();
    others.set(cpu, false);
    if (others.none()) {
        return Status::BadState;
    }

    if (auto const status = DpcRunner::stop_workers(cpu, deadline); status != Status::Ok) {
        return status;
    }
    auto const status =
        IdlePowerThread::Current::get(cpu).transition(IdlePowerThread::State::Offline, deadline);
    if (status != Status::Ok) {
        // Refused before it was asked for, or withdrawn at |deadline| before
        // the CPU took it up: either way the CPU is as it was.
        DpcRunner::start_workers(cpu);
        return status;
    }

    // The CPU halts straight after it says it is offline; reset it only once it has, so no lock it
    // took is left held. Not bounded by |deadline|: what is left is a cache write-back and a store,
    // with interrupts off.
    auto &idler = IdlePowerThread::Current::get(cpu);
    while (!idler.has_halted()) {
        arch::spin_hint();
    }
    if (auto const held = arch_deactivate_cpu(cpu); held != Status::Ok) {
        // Halted all the same; bringing it back starts with an INIT anyway.
        log::warn("CPU[{}] did not take the INIT that holds it: {}", cpu, to_string(held));
    }
    take_over_queues(cpu);
    return Status::Ok;
#endif // #ifndef CONFIG_CPU_HOTPLUG
}

auto bring_cpu_online(CpuNum const cpu) -> Status {
    if (!is_possible(cpu)) {
        return Status::InvArgs;
    }
#ifndef CONFIG_CPU_HOTPLUG
    return Status::NotSupported;
#else
    Guard<sync::Mutex> guard{HOTPLUG_LOCK};
    auto &idler = IdlePowerThread::Current::get(cpu);
    if (idler.state() != IdlePowerThread::State::Offline) {
        return Status::BadState;
    }
    if (auto const status =
            idler.transition(IdlePowerThread::State::Running,
                             time::Deadline::at(time::SteadyClock::now() + COMING_BACK_WITHIN));
        status != Status::Ok) {
        // Either it never arrived, or it did and halted again because a hook failed: in both cases
        // it touches its queues no more, and a hook that ran may have put something there.
        take_over_queues(cpu);
        return status;
    }
    DpcRunner::start_workers(cpu);
    return Status::Ok;
#endif // #ifndef CONFIG_CPU_HOTPLUG
}
auto cpu_hotplug_lock() -> lockdep::Lock<sync::Mutex> & {
    return HOTPLUG_LOCK;
}

namespace {
    using Hooks = std::span<CpuHotplugHook const>;

    /// Runs the offline halves of the hooks of |level| in |up|, the last first.
    auto take_down(Hooks const up, u8 const level) -> void {
        for (auto it = up.rbegin(); it != up.rend(); ++it) {
            if (static_cast<u8>(it->level) == level && it->offline != nullptr) {
                it->offline();
            }
        }
    }

    /// Runs the offline halves of every hook below |level|, the highest level first.
    auto take_down_below(u8 level) -> void {
        while (level-- > 0) {
            take_down(hooks(), level);
        }
    }
} // namespace

/// A level at a time, so the table needs no sorting: the linker lays the records out in no set
/// order, and the few levels make one walk per level cheaper than keeping it sorted. Within a level
/// the online halves run in table order and the offline halves in reverse, so a level comes down as
/// it went up.
auto run_offline_hooks() -> void {
    take_down_below(static_cast<u8>(CpuHotplugLevel::Count));
}

auto run_online_hooks() -> Status {
    auto const table = hooks();
    for (u8 level = 0; level < static_cast<u8>(CpuHotplugLevel::Count); ++level) {
        for (usize i = 0; i < table.size(); ++i) {
            auto const &hook = table[i];
            if (static_cast<u8>(hook.level) != level || hook.online == nullptr) {
                continue;
            }
            if (auto const status = hook.online(); status != Status::Ok) {
                log::warn("CPU[{}] cannot come back: {} answers {}", Cpu::id(), hook.name,
                          to_string(status));
                take_down(table.first(i), level);
                take_down_below(level);
                return status;
            }
        }
    }
    return Status::Ok;
}
} // namespace ours::task
