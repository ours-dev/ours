/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/cpu_local.hpp>
#include <ours/sync/chain_lock.hpp>

namespace ours::sync {
namespace {
    /// One plus the CPU's number, so that zero stays free to say "nobody".
    auto holder_state() -> usize {
        return usize(mm::CpuLocal::current_cpu()) + 1;
    }
} // namespace

ChainLock::~ChainLock() {
    DEBUG_ASSERT(!is_locked());
}

auto ChainLock::record_holder() -> void {
    m_holder.store(holder_state(), std::memory_order_relaxed);
    spinlock::priv::note_lock_taken();
}

auto ChainLock::forget_holder() -> void {
    spinlock::priv::note_lock_dropped();
    m_holder.store(0, std::memory_order_relaxed);
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto ChainLock::acquire_in_chain() -> Result {
    auto const result = m_chain.acquire_in_chain();
    if (result == Result::Ok) {
        record_holder();
    }
    return result;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto ChainLock::try_acquire() -> Result {
    auto const result = m_chain.try_acquire();
    if (result == Result::Ok) {
        record_holder();
    }
    return result;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto ChainLock::acquire_first_in_chain() -> void {
    // Re-acquiring from the holder's own CPU can never succeed; trap instead of spinning for good.
    DEBUG_ASSERT(!is_held());

    m_chain.acquire_first_in_chain();
    record_holder();
}

auto ChainLock::is_held_by_transaction() const -> bool {
    return m_chain.is_held_by_active();
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto ChainLock::release() -> void {
    assert_held();

    forget_holder();

    m_chain.release();
}

auto ChainLock::is_locked() const -> bool {
    return !m_chain.is_unlocked();
}

auto ChainLock::is_held() const -> bool {
    return m_holder.load(std::memory_order_relaxed) == holder_state();
}

auto ChainLock::assert_held() const -> void {
    ASSERT(m_holder.load(std::memory_order_relaxed) == holder_state());
}

} // namespace ours::sync
