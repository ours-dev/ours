/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_PLATFORM_PC_ISA_HPP
#define OURS_PLATFORM_PC_ISA_HPP 1

#include <ours/types.hpp>

namespace ours::platform::pc {
/// The fixed IRQ line assignments of the legacy PC/AT interrupt controllers.
///
/// These are *ISA* numbers, the ones the ACPI interrupt source overrides are written in terms of;
/// apic_io_isa_to_global() maps one to its global system interrupt, and the two often differ (IRQ 0
/// is commonly delivered on GSI 2). Past the platform the GSI is the pin: it indexes the IO-APIC's
/// redirection table and picks the vector. The irq layer names the line made for a pin by its own
/// number, its virq, which is what irq::attach() takes; isa_irq_line() below turns an ISA number
/// into it.
///
/// Typed constants (IsaIrqNum) rather than macros, so they convert only where a conversion makes
/// sense.
using IsaIrqNum = u8;

constexpr auto ISA_IRQ_PIT = IsaIrqNum(0);
constexpr auto ISA_IRQ_KEYBOARD = IsaIrqNum(1);
constexpr auto ISA_IRQ_PIC2 = IsaIrqNum(2);
constexpr auto ISA_IRQ_SERIAL2 = IsaIrqNum(3);
constexpr auto ISA_IRQ_SERIAL1 = IsaIrqNum(4);
constexpr auto ISA_IRQ_PRINTER1 = IsaIrqNum(7);
constexpr auto ISA_IRQ_CMOSRTC = IsaIrqNum(8);
constexpr auto ISA_IRQ_PS2MOUSE = IsaIrqNum(12);
constexpr auto ISA_IRQ_IDE0 = IsaIrqNum(14);
constexpr auto ISA_IRQ_IDE1 = IsaIrqNum(15);

/// The interrupt line ISA IRQ `isa_irq` arrives on, by its virq.
///
/// Behavior: resolves through the MADT's overrides to the IO-APIC pin's virq.
/// Used by kernel-only PC drivers and tests; syscalls take platform pin numbers.
///
/// Returns:
///   - The line's virq, or VIrqNum::Invalid if `isa_irq` is past 15, is the
///     cascade (ISA 2), or has no line.
[[nodiscard]]
auto isa_irq_line(u32 isa_irq) -> VIrqNum;
} // namespace ours::platform::pc

#endif // #ifndef OURS_PLATFORM_PC_ISA_HPP
