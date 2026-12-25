/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef PCI_PCI_HPP
#define PCI_PCI_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>
#include <bit>
#include <concepts>
#include <span>
#include <string_view>
#include <utility>

#include <ustl/result.hpp>

/// The PCI configuration-space reader and the bus-0 enumerator, over an ECAM window the caller maps
/// (the route service names its base; 4 KiB per function page), with the BAR probe and assignment a
/// hot-plugged device needs: firmware assigns BARs at boot only, so a device that appears later is
/// lit by writing its bars here, from the sizing this library computes.
///
/// Bytes only, no system call: it reads whatever window the caller maps, and the tests feed it an
/// array, a fake ECAM in host memory.
namespace pci {

/// The ECAM stride: one 4 KiB function page per bus-device-function, the
/// geometry the route service's window is laid out with. A function's page
/// index on a bus is device * FUNCTIONS_PER_DEVICE + function, and a bus
/// walks all of them -- 32 devices times 8 functions. A bus's slice of the
/// window is BUS_BYTES wide, so a driver that walks more than bus 0 makes
/// one Config per bus over the window's subspans.
inline constexpr auto FUNCTION_STRIDE = usize{4096};
inline constexpr auto DEVICES_PER_BUS = usize{32};
inline constexpr auto FUNCTIONS_PER_DEVICE = usize{8};
inline constexpr auto FUNCTIONS_PER_BUS = DEVICES_PER_BUS * FUNCTIONS_PER_DEVICE;
inline constexpr auto BUS_BYTES = FUNCTIONS_PER_BUS * FUNCTION_STRIDE;

/// A configuration space: the ECAM window's bytes for one bus, and the
/// reads and writes a driver needs on its functions. All access is through
/// the window; nothing here talks to a device.
///
/// The window is device registers, not memory: a store changes what the
/// device does and what the next load answers. So each read and write here is
/// exactly one volatile access of the register's own width, at an offset that
/// is a multiple of that width. Written a byte at a time, a BAR or a bridge
/// window that is decoding would answer at three addresses nobody asked for on
/// the way to the one meant.
///
/// The optional probe-mask table is the sizing hardware's answer sheet: one
/// word per config word, what the device reads back when all ones are
/// stored to that register (the sizing write). Real hardware answers the
/// mask; the fake in a host test seeds the table, and the same code path
/// -- write all ones, read the mask -- runs in both.
class Config final {
  public:
    /// The configuration space of one bus, over |bytes|, BUS_BYTES of ECAM
    /// window.
    ///
    /// Behavior: |probe_masks|, one word per config word (offset/4), is the
    /// sizing hardware's answer sheet; empty for a window whose reads return
    /// what was stored.
    ///
    /// Pre:
    ///   - |bytes| starts on a 4-byte boundary.
    Config(std::span<u8 volatile> bytes, std::span<u32 const> const probe_masks = {})
        : m_bytes(bytes), m_probe_masks(probe_masks) {}

    /// The 8-bit register at |offset| of function |index| (0..31): the
    /// byte registers the walk's callers read behind the ids -- the bridge
    /// header's secondary bus, the interrupt pin.
    [[nodiscard]]
    auto read8(usize const index, usize const offset) const -> u8 {
        return register_at<u8>(index, offset);
    }

    /// The 16-bit register at |offset| of function |index| (0..31).
    [[nodiscard]]
    auto read16(usize const index, usize const offset) const -> u16 {
        return register_at<u16>(index, offset);
    }

    /// The 32-bit register at |offset| of function |index|. When the stored
    /// word is all ones and the function's own probe-mask entry names this
    /// word, the mask is what reads back -- the sizing hardware's answer,
    /// keyed per function like the table's writer seeds it.
    [[nodiscard]]
    auto read32(usize const index, usize const offset) const -> u32 {
        u32 const value = register_at<u32>(index, offset);
        auto const word = offset / 4 + index * (FUNCTION_STRIDE / 4);
        if (value == 0xFFFF'FFFF && word < m_probe_masks.size()) {
            return m_probe_masks[word];
        }
        return value;
    }

    /// Writes the 16-bit register at |offset| of function |index|.
    auto write16(usize const index, usize const offset, u16 const value) -> void {
        register_at<u16>(index, offset) = value;
    }

    /// Writes the 32-bit register at |offset| of function |index|.
    auto write32(usize index, usize offset, u32 value) -> void {
        register_at<u32>(index, offset) = value;
    }

  private:
    /// The register at |offset| of function |index|, to be loaded or stored in
    /// one access.
    ///
    /// Pre:
    ///   - |offset| is a multiple of sizeof(Register).
    template <std::unsigned_integral Register>
    [[nodiscard]]
    auto register_at(usize const index, usize const offset) const -> Register volatile & {
        // Configuration space is little-endian, and the load takes its bytes as they lie.
        static_assert(std::endian::native == std::endian::little);
        return *reinterpret_cast<Register volatile *>(&m_bytes[index * FUNCTION_STRIDE + offset]);
    }

    /// The window, mutable: the BAR probe writes all ones through it.
    std::span<u8 volatile> m_bytes;
    std::span<u32 const> m_probe_masks;
};

/// One in-use function, as the walk reports it: the ids a driver matches
/// and the raw BAR registers it probes. |index| is the function's page
/// index on the bus, device * 8 + function.
struct Function {
    usize index = 0;
    u16 vendor = 0;
    u16 device = 0;
    /// Class code as the config space packs it: base<<16 | sub<<8 | iface.
    u32 class_code = 0;
    /// The six raw BAR registers, read as they lie.
    std::array<u32, 6> bars{};
};

/// Walks bus 0's function pages, visiting each in-use one (vendor register
/// reads 0xFFFF for the vacant slots). |visit| answers false to stop early.
template <typename Visit>
auto walk_bus0(Config const &config, Visit &&visit) -> void {
    for (auto index = usize{0}; index < FUNCTIONS_PER_BUS; ++index) {
        if (config.read16(index, 0) == 0xFFFF) {
            continue;
        }
        auto fn = Function{.index = index,
                           .vendor = config.read16(index, 0),
                           .device = config.read16(index, 2),
                           .class_code = config.read32(index, 8) >> 8};
        for (auto bar = usize{0}; bar < 6; ++bar) {
            fn.bars[bar] = config.read32(index, 0x10 + bar * 4);
        }
        if (!visit(fn)) {
            return;
        }
    }
}
} // namespace pci

#endif // #ifndef PCI_PCI_HPP
