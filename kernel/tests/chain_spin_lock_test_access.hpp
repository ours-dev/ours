/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_CHAIN_SPIN_LOCK_TEST_ACCESS_HPP
#define OURS_KERNEL_TESTS_CHAIN_SPIN_LOCK_TEST_ACCESS_HPP 1

#include <ours/sync/chain_spin_lock.hpp>

#include <concurrent/chain_lock_test_access.hpp>

namespace ours::sync {
/// For tests only: one CPU standing for a second holder, and a look at whose token a lock holds.
struct ChainSpinLockTestAccess {
    using Token = concurrent::ChainLockToken;
    using Result = ChainSpinLock::Result;

    /// A token, younger than every one drawn before it, a transaction's included.
    static auto draw() -> Token {
        return concurrent::ChainLockTestAccess::draw();
    }

    static auto token_of(ChainSpinLock const &lock) -> Token {
        return lock.m_chain.holder();
    }

    /// One attempt at |lock| under |token|, in no transaction. Interrupts are off until drop().
    static auto hold(ChainSpinLock &lock, Token token) -> Result {
        auto const result = concurrent::ChainLockTestAccess::hold(lock.m_chain, token);
        if (result == Result::Ok) {
            lock.record_holder();
        }
        return result;
    }

    /// Frees a lock taken by hold(), on the CPU that took it.
    static auto drop(ChainSpinLock &lock) -> void {
        lock.assert_held();
        lock.forget_holder();
        concurrent::ChainLockTestAccess::drop(lock.m_chain);
    }
};

} // namespace ours::sync

#endif // #ifndef OURS_KERNEL_TESTS_CHAIN_SPIN_LOCK_TEST_ACCESS_HPP
