/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_CPU_HPP
#define OURS_CPU_HPP 1

#include <ours/cpu_mask.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>

namespace ours {

class Cpu {
  public:
    enum class State : usize {
        Possible,
        Present,
        Online,
        Count,
    };

    static auto id() -> CpuNum;

    /// The node a CPU belongs to is mm::current_node() or mm::CpuNodeMap::node_of().

    /// Acquire, paired with the release in set_state(): a CPU that reads this bit set also sees
    /// everything the CPU that set it did beforehand (its per-CPU area, its idle thread, its
    /// scheduler marked active). x86_bring_aps() spins on it before starting the next CPU. The mask
    /// is atomic so that spin cannot be hoisted out of its loop.
    [[nodiscard]]
    static auto is_online(CpuNum cpu) -> bool {
        return ONLINE.load(std::memory_order_acquire).test(cpu);
    }

    static auto set_state(CpuNum cpu, State state, bool enabled = true) -> void {
        if (state != State::Online) {
            immutable_mask(state).set(cpu, enabled);
            return;
        }

        // A CAS loop, since two CPUs flipping different bits at once would each store a word
        // missing the other's (see Scheduler::set_state()). Release, so everything done before
        // joining is visible to whoever sees the bit; sequentially consistent when the CPU joins,
        // so its store is ordered before its next read, which irq_rcu_synchronize() depends on.
        auto success = std::memory_order_release;
        if (enabled) {
            success = std::memory_order_seq_cst;
        }
        auto expected = ONLINE.load(std::memory_order_relaxed);
        for (;;) {
            auto desired = expected;
            desired.set(cpu, enabled);
            if (ONLINE.compare_exchange_weak(expected, desired, success,
                                             std::memory_order_relaxed)) {
                return;
            }
        }
    }

    static auto set_state(State state, bool enabled = true) -> void {
        set_state(id(), state, enabled);
    }

    /// Possible and Present are written once by the boot CPU while it parses the MADT, so they are
    /// plain masks handed out by reference (srat.cpp narrows the possible set in place, and
    /// ClockEventDevice points at it for "any CPU"). Online is the only one that changes afterwards
    /// and the only one another CPU writes; it comes back by value.
    [[nodiscard]]
    static auto possible_mask() -> CpuMask & {
        return immutable_mask(State::Possible);
    }

    [[nodiscard]]
    static auto present_mask() -> CpuMask & {
        return immutable_mask(State::Present);
    }

    /// A snapshot. The set may have grown by the time the caller looks at it,
    /// which is true of anything read out of a mask other CPUs are joining.
    [[nodiscard]]
    static auto online_mask() -> CpuMask {
        return ONLINE.load(std::memory_order_acquire);
    }

    /// The Online mask itself, for the one caller that must follow it rather than copy it:
    /// CpuAffinity::set_affinity_hard_shared() loads it on every query, so a thread whose hard
    /// affinity is "wherever is online" widens as secondaries come up. Everyone else wants
    /// online_mask().
    [[nodiscard]]
    static auto online_mask_live() -> std::atomic<CpuMask> const & {
        return ONLINE;
    }

    [[nodiscard]]
    static auto num_possible_cpus() -> usize {
        return possible_mask().count();
    }

    [[nodiscard]]
    static auto num_present_cpus() -> usize {
        return present_mask().count();
    }

    [[nodiscard]]
    static auto num_online_cpus() -> usize {
        return online_mask().count();
    }

  private:
    static constexpr auto NUM_STATES = static_cast<usize>(State::Count);

    [[nodiscard]]
    static auto immutable_mask(State state) -> CpuMask & {
        return STATES[static_cast<usize>(state)];
    }

    /// Only Possible and Present live here; Online is ONLINE. Its slot stays so the array is
    /// indexable by State.
    static std::array<CpuMask, NUM_STATES> STATES;

    static std::atomic<CpuMask> ONLINE;
};

/// A CpuMask that is not lock-free would call libatomic, which this kernel does not have; this
/// bounds MP_MAX_CPUS (one 64-bit word today).
static_assert(std::atomic<CpuMask>::is_always_lock_free,
              "MP_MAX_CPUS is too large for a lock-free CPU mask");

inline auto cpu_possible_mask() -> CpuMask & {
    return Cpu::possible_mask();
}

/// The two constant masks: no CPU, and every CPU the kernel was built for, which is wider than
/// cpu_possible_mask(). Returned by reference to one static object because callers keep a pointer
/// (ClockEventDevice records `CpuMask const *`).
inline auto cpu_none_mask() -> CpuMask const & {
    static constexpr CpuMask NONE{};
    return NONE;
}

inline auto cpu_all_mask() -> CpuMask const & {
    static constexpr CpuMask ALL = CpuMask{}.set();
    return ALL;
}

} // namespace ours

#endif // OURS_CPU_HPP
