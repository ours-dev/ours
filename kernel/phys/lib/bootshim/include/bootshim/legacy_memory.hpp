/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef BOOTSHIM_LEGACY_MEMORY_HPP
#define BOOTSHIM_LEGACY_MEMORY_HPP 1

#include <algorithm>
#include <array>
#include <limits>
#include <span>

#include <multiboot/view.hpp>
#include <obi/package_format.hpp>
#include <ours/types.hpp>
#include <ustl/mem/align.hpp>
#include <ustl/option.hpp>

/// What a boot-shim does with a legacy platform's memory map, separated from the shim that does it.
/// A boot-shim translates one bootloader protocol into the vocabulary everything downstream speaks,
/// and the memory map is the part with decisions in it: which firmware range types count as usable
/// RAM, what to do when there are more ranges than a boot image can hold without an allocator, and
/// where in the map there is room to place the next image. It lives here rather than in
/// kernel/arch/x86/phys/bootshim/shim.cpp so a host test can exercise it.
///
/// Nothing here prints or panics: the shim decides how loud a truncated map or failed placement
/// should be. Both functions report what happened and let the caller react.
namespace bootshim {
using ours::PhysAddr;

using MemoryMap = multiboot::View::MemoryMap;

/// Upper bound on the firmware-reported ranges a boot-shim converts: there is no allocator yet
/// where a shim reads this map, so the count is fixed, and a platform that hands more is reported
/// loudly (missing ranges silently become "not usable").
inline constexpr auto MAX_LEGACY_MEMORY_RANGES = usize{64};

using LegacyMemoryRanges = std::array<obi::MemoryRange, MAX_LEGACY_MEMORY_RANGES>;

/// What convert() managed to do. `dropped` is non-zero only when the platform reported more ranges
/// than MAX_LEGACY_MEMORY_RANGES. It is separate from `converted` so the shim can name it when it
/// warns: "converted 64 of 71" says how much of the memory map went missing, "truncated" does not.
struct Conversion final {
    usize converted;
    usize dropped;
};

/// Owns one legacy memory map's rewrite into the obi::MemoryRange vocabulary a real OBI memory item
/// carries, so whether ranges arrived as an OBI item or through a shim's side channel changes only
/// how they were delivered, not their shape. Every member is inline: lib/bootshim is a header-only
/// seam (the host toolchain cannot evaluate //kernel/phys targets, so this lib depends on none of
/// them).
class LegacyMemoryTranslator final {
  public:
    /// Rewrites `map` into m_ranges in map order (the firmware's, not sorted by usefulness, so a
    /// truncated tail can be RAM), stopping at MAX_LEGACY_MEMORY_RANGES; ranges past that point are
    /// counted, not written. A second convert() on the same object resets it first, so one instance
    /// serves a retry.
    [[nodiscard]]
    auto convert(MemoryMap const &map) -> Conversion {
        m_converted = 0;
        auto const total = map.count();
        m_converted = std::min(total, MAX_LEGACY_MEMORY_RANGES);
        for (usize index = 0; index < m_converted; ++index) {
            auto const entry = map.range(index);
            m_ranges[index] = obi::MemoryRange{
                .base = entry.addr,
                .length = entry.len,
                .type = static_cast<u32>(to_obi_type(entry.type)),
                .reserved = 0,
            };
        }
        return {.converted = m_converted, .dropped = total - m_converted};
    }

    /// The converted prefix -- size() always equals the Conversion::converted
    /// of the last convert() call.
    [[nodiscard]]
    auto ranges() const -> std::span<obi::MemoryRange const> {
        return {m_ranges.data(), m_converted};
    }

    /// Finds `alignment`-aligned room for `size` bytes of Available memory at or after `floor`. A
    /// bump allocator over the platform's own memory map: where a shim needs this, the phys runtime
    /// that owns BootMem is not loaded yet.
    ///
    /// `floor` is the caller's whole means of protecting anything: the returned range starts at or
    /// after it, but nothing guarantees that something the caller cares about is not inside it. A
    /// caller with several things to avoid passes the highest end among them and gives up the
    /// memory below.
    ///
    /// Returns NONE when no Available region has room, including when `alignment` is not a power of
    /// two, for which no aligned address is meaningful.
    [[nodiscard]]
    static auto find_scratch(MemoryMap const &map, PhysAddr const floor, usize const size,
                             usize const alignment) -> ustl::Option<PhysAddr> {
        if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
            return ustl::NONE;
        }
        for (usize index = 0; index < map.count(); ++index) {
            auto const region = map.range(index);
            if (region.type != multiboot::MultibootMmapEntry::Available || region.len < size) {
                continue;
            }
            if (region.addr > std::numeric_limits<u64>::max() - region.len) {
                // Malformed entry: MemoryMap::from rejects these in principle; not assumed here.
                continue;
            }
            auto const region_end = region.addr + region.len;
            auto const candidate = ustl::round_up(std::max(region.addr, static_cast<u64>(floor)),
                                                  static_cast<u64>(alignment));
            if (candidate < region.addr || candidate >= region_end ||
                region_end - candidate < size) {
                continue;
            }
            return ustl::some(static_cast<PhysAddr>(candidate));
        }
        return ustl::NONE;
    }

    /// Multiboot2 distinguishes several flavours of unusable memory (reserved, ACPI reclaimable,
    /// NVS, bad RAM); OBI's early vocabulary does not, and the consumer (BootMem, through
    /// arch_detect_memory()) only asks "may I allocate here". Anything that is not plain Available
    /// folds to Reserved.
    [[nodiscard]]
    static constexpr auto to_obi_type(u32 const multiboot_type) noexcept -> obi::MemoryRangeType {
        return multiboot_type == multiboot::MultibootMmapEntry::Available
                   ? obi::MemoryRangeType::Ram
                   : obi::MemoryRangeType::Reserved;
    }

  private:
    LegacyMemoryRanges m_ranges{};
    usize m_converted{0};
};

} // namespace bootshim

#endif // BOOTSHIM_LEGACY_MEMORY_HPP
