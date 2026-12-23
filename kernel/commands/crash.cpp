/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `crash how=<panic|panic-locked|panic-smp|exception|stack-overflow>`: takes the machine down on
// purpose to exercise the panic path.
//
//   crash how=panic          call ours::panic() with a fixed message
//   crash how=panic-locked   the same, holding the serial logger's lock
//   crash how=panic-smp      every online CPU panics at the same moment
//   crash how=exception      raise an invalid opcode in the kernel
//   crash how=stack-overflow run off the end of this thread's kernel stack
//
// scripts/kshell_run.py knows a `crash` command ends the machine, and checks the report that
// follows.
#include <ours/cpu.hpp>
#include <ours/ipi_service.hpp>
#include <ours/panic.hpp>
#include <ours/start.hpp>

#include <atomic>
#include <string_view>

#include <arch/spin_hint.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <logz4/log.hpp>

namespace {
/// The take-downs `crash how=` names, kept static so the choices check can read it.
constexpr std::string_view HOW_CHOICES[] = {"panic", "panic-locked", "panic-smp", "exception",
                                            "stack-overflow"};

/// The message `crash how=panic` panics with; fixed so checks can find it in the serial log.
constexpr auto PANIC_MESSAGE = std::string_view("crash: deliberate panic from the kernel shell");

/// Where the CPUs of `crash panic-smp` meet before they panic.
struct Rendezvous {
    std::atomic<usize> arrived;
    usize expected;
};

/// One CPU's share of `crash panic-smp`: count in, wait for every other CPU, panic.
///
/// The wait makes the panics simultaneous, the window the one-report guard in vpanic() covers. It
/// is unbounded: a CPU that never arrives hangs the test, and the hang is the report.
auto panic_together(void *context) -> void {
    auto &rendezvous = *static_cast<Rendezvous *>(context);
    rendezvous.arrived.fetch_add(1, std::memory_order_relaxed);
    while (rendezvous.arrived.load(std::memory_order_relaxed) < rendezvous.expected) {
        arch::spin_hint();
    }
    ours::panic(PANIC_MESSAGE);
}

/// More calls of overflow_stack() than any kernel stack has room for.
constexpr auto OVERFLOW_CALLS = usize{1} << 20;

/// Calls itself |calls| times, each call a little deeper in the stack, until the stack runs out. The
/// read after the inner call is what keeps the compiler from turning the calls into a loop.
[[gnu::noinline]]
auto overflow_stack(usize const calls) -> usize {
    volatile usize frame[32];
    frame[0] = calls;
    if (calls == 0) {
        return 0;
    }
    auto const below = overflow_stack(calls - 1);
    return below + frame[0];
}

auto crash_command(gktl::Invocation const &invocation) -> int {
    auto options = gktl::Options{"crash"};
    options.add<std::string_view>("how")
        .required()
        .choices(HOW_CHOICES)
        .help("what to take down: panic, panic-locked, panic-smp, exception or stack-overflow");

    auto const parsed = options.parse(invocation);
    if (parsed.is_err()) {
        gktl::reject(options, parsed.unwrap_err());
        return 1;
    }
    auto const how = parsed.unwrap().get<std::string_view>("how");
    if (how == "panic") {
        ours::panic(PANIC_MESSAGE);
    }
    if (how == "exception") {
        // A trap instruction: #UD on x86, taken in kernel mode.
        __builtin_trap();
    }
    if (how == "stack-overflow") {
        auto const used = overflow_stack(OVERFLOW_CALLS);
        log::error("crash: {} calls fit in the kernel stack", used);
        return 1;
    }
    if (how == "panic-locked") {
        ours::hold_console_lock_forever();
        ours::panic(PANIC_MESSAGE);
    }
    if (how == "panic-smp") {
        auto const cpus = ours::Cpu::num_online_cpus();
        if (cpus < 2) {
            log::warn("crash: panic-smp needs at least two online CPUs, have {}", cpus);
            return 1;
        }
        // On this stack: safe because sync_exec() never returns, so the frame outlives every
        // reader.
        auto rendezvous = Rendezvous{.arrived = 0, .expected = cpus};
        ours::IpiService::sync_exec(ours::Cpu::online_mask(), panic_together, &rendezvous);
        ours::unreachable();
    }
    ours::unreachable();
}
} // namespace

GKTL_COMMAND(Crash, "crash", crash_command,
             "crash how=<panic|panic-locked|panic-smp|exception|stack-overflow>: take the machine "
             "down on purpose, to test the panic path")
