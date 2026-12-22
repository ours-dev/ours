/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_COUNTERS_HPP
#define OURS_COUNTERS_HPP 1

#include <ours/types.hpp>

#include <ustl/util/enum_bits.hpp>

// The kernel's measurement counters, as the kernel hands them to user space: two read-only VMOs,
// the startup handles HandleType::VmoCounters and HandleType::VmoCounterNames. A handle to them is
// the right to read the counters, and nothing else grants it. The layout is ABI and never changes;
// a different one gets a new version.
//
// VmoCounterNames holds a CounterTable, then counter_count CounterDescriptors, in the order the
// kernel keeps its counters in. All fields are little-endian.
//
// VmoCounters holds the counts: the counter at index i of the table has, on CPU c, the 8-byte
// signed count at byte c * stride_bytes + i * 8, for c below cpu_count. stride_bytes is a whole
// number of pages and the bytes after the counts in a CPU's part are zero. A count is written by
// its CPU while it is read, so a read is one value the count really had; it is not a snapshot
// across counters or CPUs. A counter of type Sum has the sum of its CPUs' counts as its value, Min
// the least and Max the greatest, and a CPU that never touched a Min or Max counter reads 0, which
// a reader must leave out of the least. A CPU that is offline keeps its part.
namespace ours {
/// "CNTR" with the first character in the low byte.
inline constexpr auto COUNTER_TABLE_MAGIC = u32{0x5254'4e43};

inline constexpr auto COUNTER_TABLE_VERSION = u32{2};

/// How a counter's value is made from the counts of its CPUs.
enum class CounterType : u8 {
    Sum = 0,
    Min = 1,
    Max = 2,
};

/// The physical unit of a counter's value, so higher-level metrics services do not have to guess
/// or hardcode units from metric names.
enum class CounterUnit : u8 {
    Count = 0,
    Nanoseconds = 1,
    Bytes = 2,
};

/// Bit flags describing a counter's semantics.
enum class CounterFlags : u8 {
    None = 0,
    /// Value only increases monotonically (e.g. cumulative event count or duration), so callers
    /// can safely compute rates and deltas.
    Monotonic = 1 << 0,
};
USTL_ENABLE_ENUM_BITMASK(CounterFlags);

/// A counter's name, a dotted path such as "schedule.steals", and its aggregation/unit/semantics.
struct CounterDescriptor {
    /// NUL terminated, so at most 60 characters.
    char name[61];
    CounterType type;
    CounterUnit unit;
    CounterFlags flags;
};
static_assert(sizeof(CounterDescriptor) == 64);

struct CounterTable {
    u32 magic;   ///< COUNTER_TABLE_MAGIC
    u32 version; ///< COUNTER_TABLE_VERSION

    /// How many CPUs have a part in VmoCounters: the most the kernel was built for.
    u32 cpu_count;

    /// How many descriptors follow, and how many 8-byte counts a CPU's part holds at least.
    u32 counter_count;

    /// The size of one CPU's part of VmoCounters.
    u32 stride_bytes;

    /// Where the first descriptor is, from the start of the VMO.
    u32 descriptors_offset;
};
static_assert(sizeof(CounterTable) == 24);
} // namespace ours

#endif // #ifndef OURS_COUNTERS_HPP
