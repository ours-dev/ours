/// Copyright(C) 2024 smallhuazi
///
/// This program is free software; you can redistribute it and/or modify
/// it under the terms of the GNU General Public License as published
/// by the Free Software Foundation; either version 2 of the License, or
/// (at your option) any later version.  ///
/// For additional information, please refer to the following website:
/// https://opensource.org/license/gpl-2-0
///
#ifndef GKTL_COUNTER_HPP
#define GKTL_COUNTER_HPP 1

#include <gktl/types.hpp>

#include <atomic>
#include <limits>
#include <span>
#include <type_traits>

#include <ours/mm/cpu_local.hpp>

namespace gktl {
class Counter {
  public:
    enum class Type : u8 {
        Sum,
        Min,
        Max,
    };

    enum class Unit : u8 {
        Count = 0,
        Nanoseconds = 1,
        Bytes = 2,
    };

    enum class Flags : u8 {
        None = 0,
        Monotonic = 1 << 0,
    };

    struct Descriptor {
        using Self = Descriptor;

        char name[61];
        Type type;
        Unit unit;
        Flags flags;

        static Self const GLOBAL_DESC_START[] LINK_NAME("__gktl_counter_desc_start");
        static Self const GLOBAL_DESC_END[] LINK_NAME("__gktl_counter_desc_end");
    };

    constexpr Counter(Descriptor const *descriptor) : m_descriptor(descriptor) {}

    ~Counter() = default;

    auto sum_across_all_cpus() -> isize {
        return operate_across_all_cpus(isize(0), [](isize x, isize y) { return x + y; });
    }

    auto max_across_all_cpus() -> isize {
        return operate_across_all_cpus(std::numeric_limits<isize>::min(), std::greater<isize>());
    }

    auto min_across_all_cpus() -> isize {
        return operate_across_all_cpus(std::numeric_limits<isize>::max(), std::less<isize>());
    }

    auto set(isize value) const -> void {
        ours::mm::CpuLocal::with_current(slot(), [value](ours::CpuNum, isize &slot) {
            std::atomic_ref slot_ref{slot};
            slot_ref.store(value, std::memory_order_relaxed);
        });
    }

    /// The calling CPU's own count.
    ///
    /// Behavior: one load, so a caller that may be moved to another CPU gets the count of a CPU it
    /// was running on at that moment, and never of one it had left.
    [[nodiscard]]
    auto get() const -> isize {
        return ours::mm::CpuLocal::read(slot());
    }

    /// |cpu|'s own count, for a report per CPU where the folds above give one
    /// number for all of them. Read while |cpu| may be adding to it: the
    /// slot is only ever touched through atomic_ref, so the value is one the
    /// count really had.
    [[nodiscard]]
    auto get(ours::CpuNum const cpu) const -> isize {
        std::atomic_ref slot_ref{ours::mm::CpuLocal::access(slot(), cpu)};
        return slot_ref.load(std::memory_order_relaxed);
    }

    /// Where this counter's slot is from the start of each CPU's counter storage, in bytes: the
    /// number a reader of the pages that storage_base() names needs, with the CPU's index times
    /// storage_bytes().
    [[nodiscard]]
    auto offset() const -> usize {
        return index() * sizeof(isize);
    }

    /// How many counters there are, and how many slots of storage: one slot to a descriptor, in the
    /// same order, is what lets a counter's index name its slot. Anyone who exports the two
    /// together first checks they are equal.
    [[nodiscard]]
    static auto count() -> usize {
        return usize(Descriptor::GLOBAL_DESC_END - Descriptor::GLOBAL_DESC_START);
    }

    [[nodiscard]]
    static auto slot_count() -> usize {
        return usize(COUNTERS_END - COUNTERS_START);
    }

    /// Every counter's descriptor, in index order.
    [[nodiscard]]
    static auto descriptors() -> std::span<Descriptor const> {
        return {Descriptor::GLOBAL_DESC_START, count()};
    }

    /// How many bytes of every CPU's unit the counters take, rounded up to whole pages: kernel.ld
    /// pads the counter section to a page boundary so that nothing but counters is on those
    /// pages. Every CPU's counters are this long, and begin at its unit's first byte.
    [[nodiscard]]
    static auto storage_bytes() -> usize {
        return usize(COUNTERS_PAGES_END - COUNTERS_START) * sizeof(isize);
    }

    /// Where |cpu|'s counters begin. Valid for every CPU below MAX_CPU, online or not: a CPU keeps
    /// its unit for life.
    [[nodiscard]]
    static auto storage_base(ours::CpuNum const cpu) -> ours::VirtAddr {
        return ours::mm::CpuLocal::resolve(ours::VirtAddr{reinterpret_cast<usize>(COUNTERS_START)},
                                           cpu);
    }

    auto add(isize delta) const -> void {
        ours::mm::CpuLocal::with_current(slot(), [delta](ours::CpuNum, isize &slot) {
            std::atomic_ref slot_ref{slot};
            slot_ref.fetch_add(delta, std::memory_order_relaxed);
        });
    }

    /// Adds |delta| to |cpu|'s count, from any CPU: the count a CPU keeps for
    /// work done on its behalf by another. An atomic add, as the add above is,
    /// so the two do not lose one another's.
    auto add(ours::CpuNum const cpu, isize const delta) const -> void {
        std::atomic_ref slot_ref{ours::mm::CpuLocal::access(slot(), cpu)};
        slot_ref.fetch_add(delta, std::memory_order_relaxed);
    }

    /// Raises |cpu|'s count to |value| if it is lower, from any CPU, by a
    /// compare-and-swap.
    auto max(ours::CpuNum const cpu, isize const value) const -> void {
        std::atomic_ref slot_ref{ours::mm::CpuLocal::access(slot(), cpu)};
        auto seen = slot_ref.load(std::memory_order_relaxed);
        while (seen < value &&
               !slot_ref.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
        }
    }

    /// Lowers |cpu|'s count to |value| if it is higher, from any CPU, by a
    /// compare-and-swap.
    auto min(ours::CpuNum const cpu, isize const value) const -> void {
        std::atomic_ref slot_ref{ours::mm::CpuLocal::access(slot(), cpu)};
        auto seen = slot_ref.load(std::memory_order_relaxed);
        while (seen > value &&
               !slot_ref.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
        }
    }

    auto max(isize value) const -> isize {
        return ours::mm::CpuLocal::with_current(slot(), [value](ours::CpuNum, isize &slot) {
            std::atomic_ref slot_ref{slot};
            auto seen = slot_ref.load(std::memory_order_relaxed);
            while (seen < value) {
                if (slot_ref.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
                    return value;
                }
            }
            return seen;
        });
    }

    auto min(isize value) const -> isize {
        return ours::mm::CpuLocal::with_current(slot(), [value](ours::CpuNum, isize &slot) {
            std::atomic_ref slot_ref{slot};
            auto seen = slot_ref.load(std::memory_order_relaxed);
            while (seen > value) {
                if (slot_ref.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
                    return value;
                }
            }
            return seen;
        });
    }

  private:
    template <typename U, typename F>
    FORCE_INLINE
    auto operate_across_all_cpus(U initial, F &&f) -> std::invoke_result_t<F, U, isize> {
        return ours::mm::CpuLocal::fold(slot(), initial, [&](ours::CpuNum, isize &counter, U acc) {
            std::atomic_ref slot{counter};
            return ustl::function::invoke(ustl::move(f), acc, slot.load(std::memory_order_relaxed));
        });
    }

    auto slot() const -> isize & {
        return COUNTERS_START[index()];
    }
    auto index() const -> usize {
        return m_descriptor - Descriptor::GLOBAL_DESC_START;
    }

    Descriptor const *m_descriptor;
    static isize COUNTERS_START[] LINK_NAME("__gktl_counter_start");
    static isize COUNTERS_END[] LINK_NAME("__gktl_counter_end");
    static isize COUNTERS_PAGES_END[] LINK_NAME("__gktl_counter_pages_end");
};

} // namespace gktl

/// @param VAR
/// @param NAME
/// @param TYPE Sum, Min or Max.
/// @param UNIT Count, Nanoseconds or Bytes.
/// @param FLAGS None or Monotonic.
#define GKTL_COUNTER_DEFINE_EX(VAR, NAME, TYPE, UNIT, FLAGS)                                       \
    LINK_SECTION(".gktl.counter.descs")                                                            \
    USED constinit static gktl::Counter::Descriptor const COUNTER_DESCRIPTOR_##VAR = {             \
        .name = NAME,                                                                              \
        .type = gktl::Counter::Type::TYPE,                                                         \
        .unit = gktl::Counter::Unit::UNIT,                                                         \
        .flags = gktl::Counter::Flags::FLAGS};                                                     \
                                                                                                   \
    CPU_LOCAL_SPECIAL(".gktl.counter.storage")                                                     \
    constinit static isize COUNTER_STORAGE_##VAR;                                                  \
                                                                                                   \
    [[maybe_unused]]                                                                               \
    static gktl::Counter VAR{&COUNTER_DESCRIPTOR_##VAR};

#define GKTL_COUNTER_DEFINE(VAR, NAME, TYPE) GKTL_COUNTER_DEFINE_EX(VAR, NAME, TYPE, Count, None)

#define GKTL_COUNTER(VAR, NAME) GKTL_COUNTER_DEFINE_EX(VAR, NAME, Sum, Count, Monotonic)
#include <algorithm>
#include <functional>

#endif // #ifndef GKTL_COUNTER_HPP
