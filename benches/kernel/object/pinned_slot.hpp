/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// A prototype of a handle slot that a lookup reads without the table's lock: a state word holding
// the slot's generation, whether it is live, and how many readers are in it
// (.agents/tasks/capability-merge/DESIGN.md). It exists to be measured, so it has the reader's side
// only; a closer would set CLOSING, wait until the readers are gone, drop the reference and move
// the generation on.
#ifndef BENCH_OBJECT_PINNED_SLOT_HPP
#define BENCH_OBJECT_PINNED_SLOT_HPP 1

#include <ours/types.hpp>

#include <atomic>

namespace bench::object {
/// Far enough from its neighbours that readers of different slots share nothing: 128 bytes is the
/// line of the widest processor the benchmarks run on, and two of the narrower ones.
template <typename Ref>
struct alignas(128) PinnedSlot {
    /// Bits 0..15 count the readers, 16 and 17 are the state, 32..63 the generation.
    static constexpr u64 ONE_READER = 1;
    static constexpr u64 LIVE = u64{1} << 16;
    static constexpr u64 CLOSING = u64{1} << 17;
    static constexpr u32 GENERATION_SHIFT = 32;

    std::atomic<u64> state{0};
    Ref object{};
    u64 table = 0;
    u32 rights = 0;

    auto install(Ref ref, u64 const table_id, u32 const granted, u32 const generation) -> void {
        object = static_cast<Ref &&>(ref);
        table = table_id;
        rights = granted;
        state.store((u64{generation} << GENERATION_SHIFT) | LIVE, std::memory_order_release);
    }

    /// Enters the slot, unless it is not live or has moved on from |generation|. While a reader is
    /// in, the object stays.
    [[nodiscard]]
    auto pin(u32 const generation) -> bool {
        auto seen = state.load(std::memory_order_relaxed);
        for (;;) {
            if ((seen & (LIVE | CLOSING)) != LIVE || (seen >> GENERATION_SHIFT) != generation) {
                return false;
            }
            if (state.compare_exchange_weak(seen, seen + ONE_READER, std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
                return true;
            }
        }
    }

    auto unpin() -> void {
        state.fetch_sub(ONE_READER, std::memory_order_release);
    }
};
} // namespace bench::object

#endif // #ifndef BENCH_OBJECT_PINNED_SLOT_HPP
