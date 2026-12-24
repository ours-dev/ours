/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/assert.hpp>
#include <ours/lockdep.hpp>
#include <ours/sync/rwlock.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>

namespace ours::sync {
using task::Interruptible;
using task::Scheduler;
using task::Thread;
using task::ThreadSignals;
using Transaction = kconcurrent::ChainLockTransaction;
using ChainGuard = kconcurrent::ChainLockGuard<ChainSpinLock>;

auto RwLock::waiter_bits(bool const has_writers, bool const has_readers) -> u64 {
    if (has_writers) {
        return HAS_WAITERS | WRITER_WAITING;
    }
    if (has_readers) {
        return HAS_WAITERS;
    }
    return 0;
}

auto RwLock::waiter_bits_locked() -> u64 {
    bool has_writers = false;
    {
        Guard<sync::ChainSpinLock, IrqSave> q_guard{m_writer_waiters.get_lock()};
        has_writers = !m_writer_waiters.is_empty();
    }
    bool has_readers = false;
    {
        Guard<sync::ChainSpinLock, IrqSave> q_guard{m_reader_waiters.get_lock()};
        has_readers = !m_reader_waiters.is_empty();
    }
    return waiter_bits(has_writers, has_readers);
}

auto RwLock::acquire() -> void {
    m_canary.verify<Self>();

    u64 expected = 0;
    if (m_state.compare_exchange_strong(expected, WRITER_ACTIVE, std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
        m_writer.store(Thread::Current::get(), std::memory_order_relaxed);
        return;
    }
    acquire_exclusive_slowpath();
}

auto RwLock::acquire_exclusive_slowpath() -> void {
    auto *const curr = Thread::Current::get();

    // One look under the locks: true once the lock is taken, false after a park
    // or when it could not park, and the caller looks again.
    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<bool> {
        ChainGuard const pi_guard{curr->get_pi_lock().lock()};
        {
            Guard<SpinLock, IrqSave> slow_guard{m_slow_lock};

            // Both queues, since the bits say who waits in either.
            ChainGuard writers_guard{m_writer_waiters.get_lock().lock(), ChainGuard::DEFER};
            ChainGuard readers_guard{m_reader_waiters.get_lock().lock(), ChainGuard::DEFER};
            if (!writers_guard.acquire_or_backoff() || !readers_guard.acquire_or_backoff()) {
                return Transaction::Action::Backoff;
            }
            Transaction::finalize();

            auto state = m_state.load(std::memory_order_relaxed);
            while (true) {
                if ((state & (WRITER_ACTIVE | READER_MASK)) == 0) {
                    auto const next = WRITER_ACTIVE | waiter_bits(!m_writer_waiters.is_empty(),
                                                                  !m_reader_waiters.is_empty());
                    if (m_state.compare_exchange_weak(state, next, std::memory_order_acquire,
                                                      std::memory_order_relaxed)) {
                        m_writer.store(curr, std::memory_order_relaxed);
                        return true;
                    }
                    continue;
                }
                if ((state & (HAS_WAITERS | WRITER_WAITING)) == (HAS_WAITERS | WRITER_WAITING)) {
                    break;
                }
                if (m_state.compare_exchange_weak(state, state | HAS_WAITERS | WRITER_WAITING,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_relaxed)) {
                    break;
                }
            }

            auto const status = m_writer_waiters.park_thread_preamble_locked(
                curr, time::Deadline::infinite(), ThreadSignals::None, Interruptible::No);
            if (Status::Ok != status) {
                return false;
            }
        }

        auto _ = m_writer_waiters.park_thread_postamble(curr, time::Deadline::infinite());
        return false;
    };

    while (true) {
        u64 fast = 0;
        if (m_state.compare_exchange_strong(fast, WRITER_ACTIVE, std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
            m_writer.store(curr, std::memory_order_relaxed);
            return;
        }
        if (Transaction::until_done(lockdep::IrqSaveAndPreemptDisable{}, attempt)) {
            return;
        }
    }
}

auto RwLock::release() -> void {
    m_canary.verify<Self>();
    DEBUG_ASSERT(m_writer.load(std::memory_order_relaxed) == Thread::Current::get(),
                 "RwLock::release called by non-owner");

    m_writer.store(nullptr, std::memory_order_relaxed);
    u64 expected = WRITER_ACTIVE;
    if (m_state.compare_exchange_strong(expected, 0, std::memory_order_release,
                                        std::memory_order_relaxed)) {
        return;
    }
    // More than the bare writer bit: somebody waits. The bit stays until the
    // waiters are served, so that nobody else gets in between.
    DEBUG_ASSERT((expected & WRITER_ACTIVE) != 0, "RwLock::release without WRITER_ACTIVE");
    release_wake_slowpath(Held::Exclusive);
}

auto RwLock::acquire_shared() -> void {
    m_canary.verify<Self>();

    auto state = m_state.load(std::memory_order_relaxed);
    while ((state & (WRITER_ACTIVE | WRITER_WAITING)) == 0) {
        if (m_state.compare_exchange_weak(state, state + 1, std::memory_order_acquire,
                                          std::memory_order_relaxed)) {
            return;
        }
    }
    acquire_shared_slowpath();
}

auto RwLock::acquire_shared_slowpath() -> void {
    auto *const curr = Thread::Current::get();
    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
        ChainGuard const pi_guard{curr->get_pi_lock().lock()};
        {
            Guard<SpinLock, IrqSave> slow_guard{m_slow_lock};
            ChainGuard readers_guard{m_reader_waiters.get_lock().lock(), ChainGuard::DEFER};
            if (!readers_guard.acquire_or_backoff()) {
                return Transaction::Action::Backoff;
            }
            Transaction::finalize();

            auto state = m_state.load(std::memory_order_relaxed);
            while (true) {
                if ((state & (WRITER_ACTIVE | WRITER_WAITING)) == 0) {
                    if (m_state.compare_exchange_weak(state, state + 1, std::memory_order_acquire,
                                                      std::memory_order_relaxed)) {
                        return Transaction::Done{};
                    }
                    continue;
                }
                if ((state & HAS_WAITERS) != 0) {
                    break;
                }
                if (m_state.compare_exchange_weak(state, state | HAS_WAITERS,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_relaxed)) {
                    break;
                }
            }

            auto const status = m_reader_waiters.park_thread_preamble_locked(
                curr, time::Deadline::infinite(), ThreadSignals::None, Interruptible::No);
            ASSERT(Status::Ok == status, "a wait with no deadline failed to start");
        }

        // Only release_wake_slowpath() ends this wait, and it has counted this
        // reader among the holders.
        auto _ = m_reader_waiters.park_thread_postamble(curr, time::Deadline::infinite());
        return Transaction::Done{};
    };
    Transaction::until_done(lockdep::IrqSaveAndPreemptDisable{}, attempt);
}

auto RwLock::release_shared() -> void {
    m_canary.verify<Self>();

    auto const prev = m_state.fetch_sub(1, std::memory_order_release);
    DEBUG_ASSERT((prev & READER_MASK) > 0, "RwLock::release_shared without active reader");
    if ((prev & READER_MASK) == 1 && (prev & HAS_WAITERS) != 0) [[unlikely]] {
        release_wake_slowpath(Held::Shared);
    }
}

auto RwLock::release_wake_slowpath(Held const released) -> void {
    arch::AutoInterruptDisabler const irq_disabler;
    ustl::Option<Thread::UnparkList> woken;
    bool writer_woken = false;
    {
        Guard<SpinLock, IrqSave> slow_guard{m_slow_lock};

        // Every waiting reader, off the queue; how many there were.
        auto const take_readers = [&]() -> u64 {
            Guard<sync::ChainSpinLock, IrqSave> q_guard{m_reader_waiters.get_lock()};
            woken = m_reader_waiters.lock_for_notify_all<Thread::UnparkList>(Status::Ok);
            if (woken.is_none()) {
                return 0;
            }
            return (*woken).size();
        };
        auto const take_writer = [&]() -> void {
            Guard<sync::ChainSpinLock, IrqSave> q_guard{m_writer_waiters.get_lock()};
            woken = m_writer_waiters.lock_for_notify_one<Thread::UnparkList>(Status::Ok);
            writer_woken = woken.is_some();
        };

        if (released == Held::Exclusive) {
            // The writer bit is still set: nobody but this changes |m_state|,
            // and one store trades the bit for the readers' count.
            auto const readers = take_readers();
            if (readers == 0) {
                take_writer();
            }
            auto bits = waiter_bits_locked();
            if (writer_woken) {
                // Readers stay out until the woken writer has had the lock.
                bits |= HAS_WAITERS | WRITER_WAITING;
            }
            m_state.store(readers | bits, std::memory_order_release);
        } else if ((m_state.load(std::memory_order_relaxed) & WRITER_ACTIVE) == 0) {
            // A writer that has taken the lock since serves the waiters when
            // it releases. Otherwise the writers go first after the readers.
            take_writer();
            if (woken.is_none()) {
                m_state.fetch_add(take_readers(), std::memory_order_relaxed);
            }
            if (!writer_woken) {
                m_state.fetch_and(~(HAS_WAITERS | WRITER_WAITING) | waiter_bits_locked(),
                                  std::memory_order_release);
            }
        }
    }

    if (woken.is_some()) {
        Scheduler::unpark_thread(ustl::move(*woken));
    }
}

auto RwLock::assert_held() const -> void {
    DEBUG_ASSERT(m_writer.load(std::memory_order_relaxed) == Thread::Current::get(),
                 "RwLock expected to be held exclusively by current thread");
}

auto RwLock::assert_held_shared() const -> void {
    auto const state = m_state.load(std::memory_order_relaxed);
    auto const held_shared = (state & READER_MASK) > 0;
    auto const held_exclusive = (state & WRITER_ACTIVE) != 0 &&
                                m_writer.load(std::memory_order_relaxed) == Thread::Current::get();
    DEBUG_ASSERT(held_shared || held_exclusive, "RwLock expected to be held shared or exclusively");
}

} // namespace ours::sync
