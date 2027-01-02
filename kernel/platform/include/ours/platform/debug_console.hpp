/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_PLATFORM_DEBUG_CONSOLE_HPP
#define OURS_PLATFORM_DEBUG_CONSOLE_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <ustl/option.hpp>

namespace ours::phys {
struct UartHandoff;
} // namespace ours::phys

namespace ours::platform {
/// Configures the unified debug UART driver from `uart`.
///
/// Behavior: called once during early boot (boot::setup_handoff()) before
/// subsystems log.
auto debug_console_init(phys::UartHandoff const &uart) -> void;

/// Writes `n` bytes from `s` to the handoff UART with serialized TX.
///
/// Behavior: disables local interrupts and holds the console TX lock across
/// the write so concurrent writers (logz4, kshell, syscall::debug_write) do
/// not interleave. In panic mode waits at most a bounded interval before
/// writing without the lock.
auto debug_console_write(char const *s, usize n) -> void;

/// Writes `n` bytes from `s` through the direct panic-mode TX path.
///
/// Behavior: used by logz4 panic bypass and emergency_write(); never blocks
/// indefinitely on a wedged lock holder.
auto debug_console_write_panic(char const *s, usize n) -> void;

/// Reads up to `capacity` bytes from the debug UART into `buffer`.
///
/// Behavior: blocks until at least one byte is available, normalizing '\r' to
/// '\n'. Uses the UART RX interrupt feeding an internal RX ring buffer after
/// InitLevel::IrqDevices, with a polling fallback earlier or when no IRQ line
/// is available. One reader waits at a time; a zero capacity returns immediately.
///
/// Returns:
///   - Ok: `*actual` holds the number of bytes copied (0 when `capacity` is 0).
///   - NotSupported: no handoff UART is configured.
///   - Other status: the waiting thread was interrupted (killed or suspended),
///     with `*actual` set to 0.
auto debug_console_read(char *buffer, usize capacity, usize *actual) -> Status;

/// Polls one byte from the RX ring or UART hardware without sleeping.
///
/// Behavior: safe before InitLevel::IrqDevices, in panic, or in debugger
/// contexts; never takes the reader mutex.
///
/// Returns:
///   - Some byte: the next normalized character, or None when none is waiting.
[[nodiscard]]
auto debug_console_poll_getc() -> ustl::Option<char>;

/// Takes the console TX lock with interrupts disabled and never releases it.
///
/// Behavior: for `crash how=panic-locked` only.
auto debug_console_hold_lock_forever() -> void;

/// Logs each online CPU's console TX wait and interrupts-off statistics.
auto debug_console_log_waits() -> void;

/// Returns the kernel IRQ line for `uart`, or VIrqNum::Invalid when none exists.
///
/// Behavior: weak default returns VIrqNum::Invalid; PC overrides for COM1/COM2.
[[nodiscard]]
auto platform_console_irq(phys::UartHandoff const &uart) -> VIrqNum;

/// Returns the hardware tick counter rate in Hz for wait-time reporting, or 0.
///
/// Behavior: weak default returns 0; PC overrides with apic_tsc_hz().
[[nodiscard]]
auto platform_console_tick_hz() -> u64;
} // namespace ours::platform

#endif // OURS_PLATFORM_DEBUG_CONSOLE_HPP
