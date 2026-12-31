/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/assert.hpp>
#include <ours/lockdep.hpp>
#include <ours/sync/rwlock.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>
#include <gktl/defer.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>

namespace ours::sync {
using task::Interruptible;
using task::OwnedWaitQueue;
using task::Thread;
using task::WaiterState;
using task::WaitMode;
using Transaction = kconcurrent::ChainLockTransaction;

// The state word keeps a holder's address without its low three bits.
static_assert(alignof(Thread) >= 8);

namespace {
    // Each acquire of either kind that did not get its RwLock at once, and how long it took.
    GKTL_COUNTER(RWLOCK_CONTENDED, "sync.rwlock.contended");
    GKTL_COUNTER_DEFINE_EX(RWLOCK_WAIT_NS, "sync.rwlock.wait_ns", Sum, Nanoseconds, Monotonic);

    /// Which waiters a release wakes, by the mode they wait in. Shared instances: a hook is asked
    /// under the queue's lock, where nothing may be constructed on first use.
    OwnedWaitQueue::INotifyRequeueHook SHARED_HOOK{
        .allow =
            [](WaiterState const &waiter) {
                if (waiter.wait_mode() == WaitMode::Shared) {
                    return OwnedWaitQueue::WakeChoice::Take;
                }
                return OwnedWaitQueue::WakeChoice::Skip;
            },
        .on_notify = [] { return true; },
        .on_requeue = [] { return false; },
    };

    OwnedWaitQueue::INotifyRequeueHook EXCLUSIVE_HOOK{
        .allow =
            [](WaiterState const &waiter) {
                if (waiter.wait_mode() == WaitMode::Exclusive) {
                    return OwnedWaitQueue::WakeChoice::Take;
                }
                return OwnedWaitQueue::WakeChoice::Skip;
            },
        .on_notify = [] { return true; },
        .on_requeue = [] { return false; },
    };
} // namespace

/// A release wakes under the queue's lock, and the thread it wakes may release by the fast path,
/// which never touches the queue, and destroy the lock: so the lock is not gone until its queue's
/// lock is free. The fence makes what that release wrote visible to what destroys the queue.
RwLock::~RwLock() {
    m_canary.verify<Self>();
    auto const &queue_lock = m_waiters.get_lock().lock();
    while (queue_lock.is_locked()) {
        arch::spin_hint();
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    DEBUG_ASSERT(m_state.load(std::memory_order_relaxed) == 0,
                 "an RwLock destroyed while held or waited for");
}

auto RwLock::acquire() -> void {
    m_canary.verify<Self>();

    u64 expected = 0;
    if (m_state.compare_exchange_strong(expected, held_by(Thread::Current::get()),
                                        std::memory_order_acquire, std::memory_order_relaxed)) {
        return;
    }
    acquire_slowpath(WaitMode::Exclusive);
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
    acquire_slowpath(WaitMode::Shared);
}

/// The lock order is this thread's PI lock, the queue's lock, then the chain of the writer that
/// holds: the direction a walk goes, and on a lock an older walk holds everything goes back.
auto RwLock::acquire_slowpath(WaitMode const mode) -> void {
    auto *const curr = Thread::Current::get();
    bool const exclusive = mode == WaitMode::Exclusive;
    auto const count = gktl::defer([start = time::SteadyClock::now()] {
        RWLOCK_CONTENDED.add(1);
        RWLOCK_WAIT_NS.add((time::SteadyClock::now() - start).count());
    });

    auto const attempt =
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<ustl::Option<Status>> {
        ChainGuard const pi_guard{curr->get_pi_lock().lock()};
        auto &queue_lock = m_waiters.get_lock().lock();
        if (auto const result = queue_lock.acquire_in_chain();
            result != ChainSpinLock::Result::Ok) {
            DEBUG_ASSERT(result == ChainSpinLock::Result::Backoff,
                         "a thread does not park in a queue it holds");
            return Transaction::Action::Backoff;
        }

        // Take it, or say in the word that this thread waits: from then on the holder releases
        // only through the queue's lock, so the writer named there stays the writer.
        auto state = m_state.load(std::memory_order_relaxed);
        while (true) {
            bool const takes =
                exclusive ? state == 0 : (state & (WRITER_ACTIVE | WRITER_WAITING)) == 0;
            if (takes) {
                auto const held = exclusive ? held_by(curr) : state + 1;
                if (m_state.compare_exchange_weak(state, held, std::memory_order_acquire,
                                                  std::memory_order_relaxed)) {
                    queue_lock.release();
                    return ustl::some(Status::Ok);
                }
                continue;
            }
            auto const flags = exclusive ? HAS_WAITERS | WRITER_WAITING : HAS_WAITERS;
            if (m_state.compare_exchange_weak(state, state | flags, std::memory_order_acq_rel,
                                              std::memory_order_relaxed)) {
                state |= flags;
                break;
            }
        }

        Thread *writer = nullptr;
        if ((state & WRITER_ACTIVE) != 0) {
            writer = writer_of(state);
            DEBUG_ASSERT(writer != curr, "an RwLock is not recursive");
        }
        // The flags stay set on a backoff, which costs the holder one release through the slow
        // path that may find nobody to wake.
        auto const locked = m_waiters.lock_for_park_and_assign_owner_locked(curr, writer);
        if (!locked) {
            queue_lock.release();
            return Transaction::Action::Backoff;
        }
        Transaction::finalize();

        if (exclusive) {
            ++m_queued_writers;
        }
        return m_waiters.enqueue_and_assign_owner_locked(curr, time::Deadline::infinite(), *locked,
                                                         Interruptible::No, nullptr, mode);
    };
    // Only serve_waiters() ends a wait here, and it has made this thread a holder.
    auto const status = OwnedWaitQueue::park(curr, time::Deadline::infinite(), attempt);
    ASSERT(status == Status::Ok, "a wait with no deadline failed to start");
}

auto RwLock::release() -> void {
    m_canary.verify<Self>();

    auto const held = held_by(Thread::Current::get());
    auto expected = held;
    if (m_state.compare_exchange_strong(expected, 0, std::memory_order_release,
                                        std::memory_order_relaxed)) {
        return;
    }
    DEBUG_ASSERT((expected & ~(HAS_WAITERS | WRITER_WAITING)) == held,
                 "RwLock::release by a thread that does not hold it");
    serve_waiters(WaitMode::Exclusive);
}

auto RwLock::release_shared() -> void {
    m_canary.verify<Self>();

    auto const before = m_state.fetch_sub(1, std::memory_order_release);
    DEBUG_ASSERT((before & WRITER_ACTIVE) == 0 && (before & HOLDERS_MASK) > 0,
                 "RwLock::release_shared without active reader");
    if ((before & HOLDERS_MASK) == 1 && (before & HAS_WAITERS) != 0) [[unlikely]] {
        serve_waiters(WaitMode::Shared);
    }
}

/// A writer's release serves every waiting reader, or else the first writer; the last reader's
/// release the first writer. With flags set nobody else can take the lock, so the word is this
/// call's to write, and it is written before the wake: the thread woken holds the lock when it runs.
auto RwLock::serve_waiters(WaitMode const released) -> void {
    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
        ChainGuard const queue_guard{m_waiters.get_lock().lock()};
        auto const readers = m_waiters.size() - m_queued_writers;
        // Readers without a writer to prefer are also those that parked behind a writer that had
        // flagged itself and then backed off.
        bool const to_readers =
            readers != 0 && (released == WaitMode::Exclusive || m_queued_writers == 0);
        auto &hook = to_readers ? SHARED_HOOK : EXCLUSIVE_HOOK;
        auto const max_wake = to_readers ? readers : usize{1};
        auto threads = m_waiters.lock_for_wake_operation_locked<Thread::UnparkList>(max_wake, hook);
        if (!threads) {
            return Transaction::Action::Backoff;
        }
        Transaction::finalize();

        u64 state = 0;
        auto option = OwnedWaitQueue::WakeOption::None;
        if (to_readers) {
            state = threads->size();
            if (m_queued_writers != 0) {
                state |= HAS_WAITERS | WRITER_WAITING;
            }
        } else if (!threads->empty()) {
            state = held_by(&*threads->front());
            --m_queued_writers;
            if (m_waiters.size() > 1) {
                state |= HAS_WAITERS;
            }
            if (m_queued_writers != 0) {
                state |= WRITER_WAITING;
            }
            option = OwnedWaitQueue::WakeOption::AssignOwner;
        }
        m_state.store(state, std::memory_order_release);
        // The last use of this lock but for letting go of the queue's: see ~RwLock().
        m_waiters.wake_threads_locked(ustl::move(*threads), hook, option);
        return Transaction::Done{};
    };
    Transaction::until_done(lockdep::IrqSaveAndPreemptDisable{}, attempt);
}

auto RwLock::assert_held() const -> void {
    DEBUG_ASSERT((m_state.load(std::memory_order_relaxed) & ~(HAS_WAITERS | WRITER_WAITING)) ==
                     held_by(Thread::Current::get()),
                 "RwLock expected to be held exclusively by current thread");
}

auto RwLock::assert_held_shared() const -> void {
    auto const state = m_state.load(std::memory_order_relaxed);
    bool const held_shared = (state & WRITER_ACTIVE) == 0 && (state & HOLDERS_MASK) > 0;
    bool const held_exclusive =
        (state & ~(HAS_WAITERS | WRITER_WAITING)) == held_by(Thread::Current::get());
    DEBUG_ASSERT(held_shared || held_exclusive, "RwLock expected to be held shared or exclusively");
}

} // namespace ours::sync
