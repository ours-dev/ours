/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/mm/cpu_local.hpp>
#include <ours/sync/chain_spin_lock.hpp>

#include <arch/spin_hint.hpp>

namespace ours::sync {
namespace {
    /// What a chain lock's waiter does between attempts.
    struct Relax {
        FORCE_INLINE
        auto operator()() const -> void {
            arch::spin_hint();
        }
    };

    /// One plus the CPU's number, so that zero stays free to say "nobody".
    auto holder_state() -> usize {
        return usize(mm::CpuLocal::current_cpu()) + 1;
    }
} // namespace

ChainSpinLock::~ChainSpinLock() {
    DEBUG_ASSERT(!is_locked());
}

auto ChainSpinLock::record_holder() -> void {
    m_holder.store(holder_state(), std::memory_order_relaxed);
    spinlock::priv::note_lock_taken();
}

auto ChainSpinLock::forget_holder() -> void {
    spinlock::priv::note_lock_dropped();
    m_holder.store(0, std::memory_order_relaxed);
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto ChainSpinLock::acquire() -> void {
    // Re-acquiring from the holder's own CPU can never succeed; trap instead of spinning for good.
    DEBUG_ASSERT(!is_held());

    // A lock taken alone is the first of a chain of one, under a token drawn for it.
    acquire_first_in_chain(concurrent::ChainLockTokenGenerator::next());
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto ChainSpinLock::try_acquire() -> bool {
    if (!m_chain.is_unlocked()) {
        return false;
    }

    // A chain lock's answer is ranked by age, which a single attempt has no use for: held is held,
    // whoever by.
    if (m_chain.try_acquire(concurrent::ChainLockTokenGenerator::next()) !=
        concurrent::ChainLock::Result::Ok) {
        return false;
    }

    record_holder();
    return true;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto ChainSpinLock::acquire_in_chain(Token const token) -> Result {
    while (true) {
        auto const result = m_chain.try_acquire(token);
        if (result == Result::Ok) {
            record_holder();
            return result;
        }

        // Held by a younger walk, which has to give way: wait for it. Every
        // other answer is the walk's to act on.
        if (result != Result::Retry) {
            return result;
        }
        arch::spin_hint();
    }
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto ChainSpinLock::try_acquire_in_chain(Token const token) -> Result {
    auto const result = m_chain.try_acquire(token);
    if (result == Result::Ok) {
        record_holder();
    }
    return result;
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto ChainSpinLock::acquire_first_in_chain(Token const token) -> void {
    m_chain.acquire_first_in_chain(token, Relax{});
    record_holder();
}

auto ChainSpinLock::sync_token(Token const token) -> void {
    assert_held();
    m_chain.sync_token(token);
}

auto ChainSpinLock::held_token() const -> Token {
    return m_chain.holder();
}

TA_NO_THREAD_SAFETY_ANALYSIS
auto ChainSpinLock::release() -> void {
    assert_held();

    forget_holder();

    // The token in the word is whoever drew it, which need not be the releasing thread: a lock
    // handed across a context switch is released by the thread on the other side. It cannot change,
    // since the lock is held.
    m_chain.release(m_chain.holder());
}

auto ChainSpinLock::is_locked() const -> bool {
    return !m_chain.is_unlocked();
}

auto ChainSpinLock::is_held() const -> bool {
    return m_holder.load(std::memory_order_relaxed) == holder_state();
}

auto ChainSpinLock::assert_held() const -> void {
    ASSERT(m_holder.load(std::memory_order_relaxed) == holder_state());
}

} // namespace ours::sync
