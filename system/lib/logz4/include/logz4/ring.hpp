/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef LOGZ4_RING_HPP
#define LOGZ4_RING_HPP 1

#include <logz4/clock.hpp>
#include <logz4/level.hpp>
#include <logz4/logger.hpp>

#include <ours/types.hpp>

namespace logz4 {
class Domain;
} // namespace logz4

namespace logz4::ring {

/// Budget of one fully assembled line, prefix and newline included. Lines
/// longer than this are cut and end with an ellipsis.
inline constexpr usize LINE_BYTES = 512;

/// Record slots: 256 lines of history (~138 KiB of .bss), enough to hold a boot's worth of context
/// around whatever ends in a panic. A compile-time constant.
inline constexpr usize SLOT_COUNT = 256;

/// Kernel/environment hooks bracketing the bounded SlotState::Writing -> Committed
/// copy window in ring::append() and ring::try_append(). Default hooks are no-ops
/// (for host tests and single-threaded phys). In the kernel, enter disables local
/// interrupts (preventing preemption and IRQ re-entry on this CPU) and returns
/// the saved interrupt state; leave restores it.
struct AppendGuardHooks final {
    using EnterFn = auto (*)() -> usize;
    using LeaveFn = auto (*)(usize) -> void;

    EnterFn enter = nullptr;
    LeaveFn leave = nullptr;
};

/// Installs the critical-section hooks for ring::append() and try_append().
///
/// Behavior: passing null function pointers restores the default no-op hooks.
auto set_append_guard(AppendGuardHooks hooks) -> void;

/// Appends one already-assembled line as the newest record in the ring.
///
/// Behavior: when full, overwrites the oldest record. Outside panic mode, the
/// bounded Writing -> Committed window runs inside the installed
/// AppendGuardHooks; in panic mode, delegates to try_append() and never spins
/// on a wedged Writing slot. `domain` is null for the anonymous domain.
auto append(char const *line, usize len, Time time, u32 cpu, Level level, Domain const *domain)
    -> void;

/// Attempts a non-blocking single-slot append into the ring.
///
/// Behavior: claims the next ticket's slot only if it is not currently in
/// SlotState::Writing so panic output can bypass a wedged slot without spinning.
///
/// Returns:
///   - true: the record was committed into the ring.
///   - false: the target slot was held in Writing and the record was skipped.
[[nodiscard]]
auto try_append(char const *line, usize len, Time time, u32 cpu, Level level, Domain const *domain)
    -> bool;

/// Replays the surviving records, oldest first, each as one write() to `sink`.
///
/// Behavior: records are stored pre-rendered, so a panic-time dump performs no
/// formatting work.
///
/// Returns:
///   - The number of records replayed.
auto dump_to(Logger &sink) -> usize;

/// Replays only the surviving records written by `only`.
auto dump_to(Logger &sink, Domain const &only) -> usize;

/// Replays only the newest `count` surviving records, oldest of them first.
auto dump_tail_to(Logger &sink, usize count) -> usize;

/// Wipes every record and restarts ticketing (test scaffolding only).
auto reset_for_test() -> void;

/// Returns the currently installed append guard hooks (test scaffolding only).
[[nodiscard]]
auto append_guard_for_test() -> AppendGuardHooks;

/// Marks `(NEXT_TICKET + offset) % SLOT_COUNT` as Writing without advancing ticketing.
///
/// Behavior: simulates a halted CPU wedged mid-copy (test scaffolding only).
///
/// Returns:
///   - The slot index to pass to unwedge_slot_for_test().
[[nodiscard]]
auto wedge_next_slot_for_test(usize offset = 0) -> usize;

/// Restores a slot wedged by wedge_next_slot_for_test() back to Free (test scaffolding only).
auto unwedge_slot_for_test(usize slot_index) -> void;

} // namespace logz4::ring

#endif // LOGZ4_RING_HPP
