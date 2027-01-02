/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/irq/entry.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/platform/debug_console.hpp>
#include <ours/start.hpp>
#include <ours/task/thread.hpp>

#include <arch/interrupt.hpp>
#include <arch/tick.hpp>
#include <gktl/init_hook.hpp>
#include <logz4/clock.hpp>
#include <logz4/domain.hpp>
#include <logz4/log.hpp>
#include <logz4/ring.hpp>

namespace {
/// Routes logz4 TX and panic bypass writes through the single Handoff::uart
/// platform console driver.
class ConsoleLogger final: public logz4::Logger {
  public:
    auto write(char const *const s, usize const n) -> void override {
        ours::platform::debug_console_write(s, n);
    }

    auto write_panic(char const *const s, usize const n) -> void override {
        ours::platform::debug_console_write_panic(s, n);
    }
};

[[clang::no_destroy]]
ConsoleLogger CONSOLE_LOGGER;

auto read_time() -> logz4::Time {
    return arch::Tick::get().value;
}

auto read_cpu() -> u32 {
    return ours::mm::CpuLocal::current_cpu();
}

/// Disables local interrupts across logz4::ring's bounded ticket-claim and
/// SlotState::Writing -> Committed copy window so this CPU cannot be preempted
/// or re-entered by an IRQ while holding SlotState::Writing. Safe before
/// CpuLocal/Threading exist and inside NMIs because it only touches this CPU's
/// interrupt flags.
auto ring_append_enter() -> usize {
    bool const was_disabled = arch::irqs_disabled();
    if (!was_disabled) {
        arch::local_irq_disable();
    }
    return was_disabled ? usize{1} : usize{0};
}

auto ring_append_leave(usize const state) -> void {
    if (state == 0) {
        arch::local_irq_enable();
    }
}

auto install_cpu() -> void {
    logz4::set_cpu(read_cpu);
}

/// The log domain of whatever is handling an interrupt on this CPU.
///
/// Upper-case like every other CPU_LOCAL in the tree, hence the NOLINT.
CPU_LOCAL
logz4::Domain const *IRQ_DOMAIN; // NOLINT(readability-identifier-naming)

/// Stand-in slot before this CPU has a current thread (early boot and AP
/// bring-up prior to adopting the idle thread).
logz4::Domain const *BOOT_DOMAIN = nullptr;

/// logz4's current-domain slot, per execution context: the interrupt's while
/// an interrupt is being handled, otherwise the running thread's.
auto domain_slot() -> logz4::Domain const *& {
    if (ours::irq::current_frame() != nullptr) {
        return ours::mm::CpuLocal::access(IRQ_DOMAIN);
    }
    if (auto *const thread = ours::task::Thread::Current::get(); thread != nullptr) {
        return thread->log_domain();
    }
    return BOOT_DOMAIN;
}

auto install_domain_slot() -> void {
    logz4::set_domain_slot(domain_slot);
}
} // namespace

auto logz4::emergency_write(char const *const s, usize const n) -> void {
    ours::platform::debug_console_write_panic(s, n);
}

namespace ours {
auto init_bootstrap_logging() -> void {
    logz4::ring::set_append_guard({
        .enter = ring_append_enter,
        .leave = ring_append_leave,
    });
    logz4::set_clock(read_time);
    logz4::init(&CONSOLE_LOGGER);
}

auto hold_console_lock_forever() -> void {
    platform::debug_console_hold_lock_forever();
}

auto log_console_waits() -> void {
    platform::debug_console_log_waits();
}
} // namespace ours

GKTL_INIT_HOOK(Logz4Cpu, install_cpu, gktl::InitLevel::CpuLocal);
GKTL_INIT_HOOK(Logz4DomainSlot, install_domain_slot, gktl::InitLevel::CpuLocal);
