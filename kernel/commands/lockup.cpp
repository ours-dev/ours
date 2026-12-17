/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `lockup <what>`: drives the lockup detector (//kernel/lib/lockup_detector) on purpose, so that
// its report can be tested.
//
//   lockup status             the detector's state: threshold, each CPU's heartbeat, and how close
//                             any CPU has come to being found stuck; reads only
//   lockup nmi                sends this CPU an NMI nothing asked for; every CPU's state is printed
//                             once and the machine panics
//   lockup spin <cpu> [<ms>]  spins CPU <cpu> with interrupts off for <ms>, or until the detector
//                             finds it stuck and reports, which ends the machine
//   lockup spin all           the same on every online CPU at once; none is left to find the
//                             others, so only an NMI from outside the machine gets a report
#include <ours/arch/mp.hpp>
#include <ours/cpu.hpp>
#include <ours/start.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <array>
#include <string_view>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <lockup_detector/lockup_detector.hpp>
#include <logz4/log.hpp>
#include <ustl/option.hpp>

namespace {
using namespace ours;

/// How long `lockup nmi` waits for its own NMI before reporting that it never came.
constexpr auto NMI_WAIT = Seconds(1);

/// `lockup nmi`. Returns only if the NMI was not sent or never arrived.
///
/// The NMI goes to this CPU through arch_mp_send_nmi(), the path the report uses for the others.
/// Preemption stays off from the CPU lookup until the NMI is sent, so the thread cannot move off
/// the CPU it targets.
auto dump_by_nmi() -> int {
    task::AutoPreemptDisabler same_cpu;
    auto const self = Cpu::id();
    auto const unsent = arch_mp_send_nmi(CpuMask::of(self));
    same_cpu.enable();
    if (unsent.any()) {
        log::error("lockup: could not send cpu{} an NMI: its ICR never went idle", self);
        return 1;
    }
    auto _ = task::Thread::Current::sleep_for(NMI_WAIT, task::Interruptible::No);
    log::error("lockup: cpu{} sent itself an NMI, and it never arrived", self);
    return 1;
}

/// How long the spinning thread spins: none for "until the report ends it".
using SpinLength = ustl::Option<Milliseconds>;

/// The spinning thread, pinned to its CPU: interrupts off, then a busy loop for |*arg|, or for
/// good.
///
/// With interrupts off the CPU takes no tick, so its heartbeat stops while the others' go on, which
/// is how a CPU spinning on a spin lock looks to the detector. Only an NMI gets in. The clock is
/// read from SteadyClock's counter, which runs with interrupts off.
auto spin_routine(void *const arg) -> i32 {
    auto const length = *static_cast<SpinLength const *>(arg);
    arch::AutoInterruptDisabler const no_tick;
    auto const start = time::SteadyClock::now();
    while (length.is_none() || time::SteadyClock::now() - start < length.value()) {
        arch::spin_hint();
    }
    return 0;
}

/// `lockup spin <cpu> [<ms>]`. Without <ms>, returns only if the spinning thread could not be
/// started.
///
/// The spinning thread is joined, so the command lasts as long as the spin, and the shell prompt
/// returning means interrupts are on again. The join also keeps |length| alive in this frame.
auto spin(CpuNum const cpu, SpinLength length) -> int {
    if (cpu >= MAX_CPU || !Cpu::is_online(cpu)) {
        log::error("lockup: cpu{} is not online", cpu);
        return 1;
    }
    auto *const thread =
        task::Thread::spawn("lockup-spin", spin_routine, &length, task::DEFAULT_PRIORITY);
    if (thread == nullptr) {
        log::error("lockup: could not start a thread to spin on cpu{}", cpu);
        return 1;
    }
    thread->set_cpu_affinity_hard(CpuMask::of(cpu));

    if (length.is_none()) {
        log::info("lockup: cpu{} spins with interrupts off until the lockup detector reports it",
                  cpu);
    } else {
        log::info("lockup: cpu{} spins with interrupts off for {} ms", cpu, length.value().count());
    }
    auto _ = thread->resume();

    auto retcode = i32{0};
    if (thread->join(&retcode, time::Deadline::infinite()) != Status::Ok) {
        log::error("lockup: the thread spinning on cpu{} could not be joined", cpu);
        return 1;
    }
    log::info("lockup: cpu{} has interrupts on again", cpu);
    return 0;
}

/// The threads of `lockup spin all`, indexed by the CPU each is pinned to;
/// null where none was made.
using SpinThreads = std::array<task::Thread *, MAX_CPU>;

/// Joins every thread in |threads|; false if one could not be joined.
auto join_all(SpinThreads const &threads) -> bool {
    auto joined = true;
    for (auto *const thread: threads) {
        if (thread != nullptr && thread->join(nullptr, time::Deadline::infinite()) != Status::Ok) {
            joined = false;
        }
    }
    return joined;
}

/// `lockup spin all`. Returns only if the spinning threads could not all be made.
///
/// Every CPU spins with interrupts off at once, so none is left to check the others and only an NMI
/// from outside the machine produces a report.
///
/// All threads are made and pinned before any is released: making one allocates a stack, and an
/// allocation may wait on other CPUs (a TLB shootdown), which never ends once some are spinning.
/// Preemption stays off during the release so the thread pinned to this CPU cannot hold it.
auto spin_all() -> int {
    auto length = SpinLength();
    auto threads = SpinThreads{};
    auto made = true;
    Cpu::online_mask().for_each([&length, &threads, &made](CpuNum const cpu) {
        auto *const thread =
            task::Thread::spawn("lockup-spin", spin_routine, &length, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            made = false;
            return;
        }
        thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        threads[cpu] = thread;
    });

    if (made) {
        log::info("lockup: every CPU spins with interrupts off; none is left to find the others, "
                  "so only an NMI from outside the machine reports them");
    } else {
        // Release the threads made so far with nothing to spin for, so they end at once and can be
        // reaped.
        log::error("lockup: could not start a thread to spin on every CPU");
        length = SpinLength(Milliseconds(0));
    }
    {
        task::AutoPreemptDisabler const together;
        for (auto *const thread: threads) {
            if (thread != nullptr) {
                // Cannot fail: a thread that is not Dead is always resumed, and these have not run.
                auto _ = thread->resume();
            }
        }
    }

    if (!join_all(threads)) {
        log::error("lockup: a thread spinning for `lockup spin all` could not be joined");
        return 1;
    }
    if (!made) {
        return 1;
    }
    return 0;
}

/// `lockup verb=spin`'s words: `cpu=<all|N>` and an optional `ms=<N>`.
auto spin_command(gktl::Parsed const &values, gktl::Options const &options) -> int {
    auto const cpu = values.get<std::string_view>("cpu");
    if (cpu == "all") {
        return spin_all();
    }
    auto const number = gktl::parse_u64(cpu);
    if (number.is_err()) {
        log::warn("lockup: cpu=<all|N> is a CPU number, or `all`, not '{}'", cpu);
        gktl::print_usage(options);
        return 1;
    }
    auto length = SpinLength();
    if (values.has("ms")) {
        length = SpinLength(Milliseconds(static_cast<Milliseconds::rep>(values.get<u64>("ms"))));
    }
    return spin(static_cast<CpuNum>(number.unwrap()), length);
}

auto lockup_command(gktl::Invocation const &invocation) -> int {
    constexpr std::string_view VERBS[] = {"status", "nmi", "spin"};
    auto options = gktl::Options{"lockup"};
    options.add<std::string_view>("verb").required().choices(VERBS).help(
        "status prints the checker's notes, nmi dumps every CPU, spin stops a CPU's tick");
    options.add<std::string_view>("cpu").help("the CPU to spin, or all");
    options.add<u64>("ms").help("how long to spin, in milliseconds");

    auto const parsed = options.parse(invocation);
    if (parsed.is_err()) {
        gktl::reject(options, parsed.unwrap_err());
        return 1;
    }
    auto const values = parsed.unwrap();
    auto const verb = values.get<std::string_view>("verb");
    if (verb == "status" || verb == "nmi") {
        if (values.has("cpu") || values.has("ms")) {
            log::error("lockup: verb={} takes no cpu or ms", verb);
            gktl::print_usage(options);
            return 1;
        }
    }
    if (verb == "status") {
        // First, so the checker's last line stays the status's last: scripts/kshell_run.py ends the
        // command there.
        ours::log_console_waits();
        lockup_detector::log_status();
        return 0;
    }
    if (verb == "nmi") {
        return dump_by_nmi();
    }
    if (!values.has("cpu")) {
        log::error("lockup: verb=spin needs cpu=<all|N>");
        gktl::print_usage(options);
        return 1;
    }
    return spin_command(values, options);
}
} // namespace

GKTL_COMMAND(Lockup, "lockup", lockup_command,
             "lockup verb=<status|nmi|spin> [cpu=<all|N>] [ms=<N>]: show the checker's notes, "
             "dump every CPU's state through an NMI, or stop one CPU's tick, or every CPU's, to "
             "be found by the detector or an NMI")
