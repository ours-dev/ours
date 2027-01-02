/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_MM_ALLOC_STATE_HPP
#define OURS_MM_ALLOC_STATE_HPP 1

#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/priv/alloc_policy.hpp>
#include <ours/node_mask.hpp>

#include <atomic>
#include <limits>

#include <ustl/rc.hpp>
#include <ustl/util/move.hpp>

namespace ours::mm {
/// Replaces the calling thread's placement policy with |policy|, none when null, and returns the
/// one it replaced, for the caller to let go of or put back. A thread's policy is its own to set,
/// so only its own allocations need to read it safely against a replacement
/// (docs/repairs/261116/mm.md item 1); it is replaced under the thread's resource lock all the
/// same, the rule for every reader that is not the thread itself. An Interleave starts again from
/// its first node.
auto set_thread_policy(ustl::Arc<AllocPolicy> policy) -> ustl::Arc<AllocPolicy>;

// Every byte a thread is made of has a name: a gap is a padding member, sized to be renamed into
// the next field that needs the room.
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wpadded"

class AllocState final {
    using Self = AllocState;

  public:
    auto enable() -> void {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        auto const count = m_disable_count.load(std::memory_order_relaxed);
        DEBUG_ASSERT(count > 0, "AllocState::enable() without matching disable()");
        m_disable_count.store(static_cast<u16>(count - 1), std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }

    auto disable() -> void {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        auto const count = m_disable_count.load(std::memory_order_relaxed);
        DEBUG_ASSERT(count < std::numeric_limits<u16>::max(),
                     "AllocState::disable() depth overflow");
        m_disable_count.store(static_cast<u16>(count + 1), std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }

    [[nodiscard]]
    auto is_enabled() const -> bool {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        return m_disable_count.load(std::memory_order_relaxed) == 0;
    }

    [[nodiscard]]
    auto has_policy() const -> bool {
        return m_has_policy.load(std::memory_order_acquire);
    }

    [[nodiscard]]
    auto policy() -> ustl::Arc<AllocPolicy> {
        return m_policy;
    }

    /// Replaces the stored placement policy and resets the turn counter.
    /// Caller holds the owning thread's resource lock and drops the returned
    /// reference outside the lock.
    [[nodiscard]]
    auto replace_policy(ustl::Arc<AllocPolicy> policy) -> ustl::Arc<AllocPolicy> {
        auto replaced = ustl::move(m_policy);
        m_policy = ustl::move(policy);
        m_has_policy.store(!!m_policy, std::memory_order_release);
        m_policy_turns = 0;
        return replaced;
    }

    /// The turn of the next allocation the thread's policy places: how many
    /// it has placed since the policy was set (AllocPolicy::place()).
    [[nodiscard]]
    auto policy_turn() const -> usize {
        return m_policy_turns;
    }

    /// Counts one allocation the policy placed (AllocRequest::placed_by_policy()),
    /// and none it did not: one that carried Gaf::ThisNode takes no turn, so an
    /// Interleave stays even however the two are mixed.
    auto count_policy_turn() -> void {
        m_policy_turns += 1;
    }

  private:
    std::atomic<u16> m_disable_count{0};
    std::atomic<bool> m_has_policy{false};
    [[maybe_unused]]
    u8 m_padding0{};
    [[maybe_unused]]
    u32 m_padding1{};
    ustl::Arc<AllocPolicy> m_policy;

    /// What policy_turn() answers. Written by the thread alone: by its
    /// allocations and by set_thread_policy(), which it alone calls.
    usize m_policy_turns = 0;
};
#pragma clang diagnostic pop
} // namespace ours::mm

#endif // #ifndef OURS_MM_ALLOC_STATE_HPP
