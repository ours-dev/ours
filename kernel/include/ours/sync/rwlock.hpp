/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_RWLOCK_HPP
#define OURS_SYNC_RWLOCK_HPP 1

#include <ours/compiler.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/sync/types.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/types.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <gktl/canary.hpp>
#include <lockdep/lock_class.hpp>
#include <lockdep/lock_policy.hpp>
#include <lockdep/lock_traits.hpp>
#include <ustl/util/noncopyable.hpp>

namespace ours::sync {
/// Sleepable, writer-fair reader-writer lock. Readers share it through `SharedGuard`
/// (`acquire_shared()` / `release_shared()`), writers hold it exclusively through `Guard`
/// (`acquire()` / `release()`).
///
/// Uncontended paths are one atomic operation on the state word, with no spin lock. Contended
/// callers park in one owned wait queue, whose owner is the writer that holds the lock: it inherits
/// the weight of every waiter, and passes it on down the chain. Readers that hold the lock are not
/// recorded and inherit nothing.
///
/// Neither side starves the other. A releasing writer gives the lock to the readers that wait, and
/// the last reader to a writer that waits. A thread woken from the queue holds the lock already, so
/// nobody can get in ahead of it.
class TA_CAPABILITY("RwLock") RwLock final {
    using Self = RwLock;

  public:
    RwLock() = default;

    /// Waits until no release is still letting go of the queue's lock.
    ///
    /// Pre:
    ///   - nobody holds the lock or waits for it.
    ~RwLock();
    USTL_NO_MOVEABLE_AND_COPYABLE(RwLock);

    TA_ACQUIRE() auto acquire() -> void;

    TA_RELEASE() auto release() -> void;

    TA_ACQUIRE_SHARED() auto acquire_shared() -> void;

    TA_RELEASE_SHARED() auto release_shared() -> void;

    /// Asserts that the calling thread holds this lock exclusively and informs
    /// Clang thread-safety analysis.
    TA_ASSERT() auto assert_held() const -> void;

    /// Asserts that this lock is held in shared mode (or exclusively by the
    /// calling thread) and informs Clang thread-safety analysis.
    TA_ASSERT_SHARED() auto assert_held_shared() const -> void;

    /// Diagnostic snapshot: whether a writer currently holds the lock.
    [[nodiscard]]
    auto is_locked_exclusive() const -> bool {
        return (m_state.load(std::memory_order_relaxed) & WRITER_ACTIVE) != 0;
    }

    /// Diagnostic snapshot: number of active shared readers.
    [[nodiscard]]
    auto num_readers() const -> usize {
        auto const state = m_state.load(std::memory_order_relaxed);
        // Under a writer the bits below the flags are its address.
        if ((state & WRITER_ACTIVE) != 0) {
            return 0;
        }
        return static_cast<usize>(state & HOLDERS_MASK);
    }

  private:
    /// The state word:
    ///
    ///     WRITER_ACTIVE   a writer holds the lock, and the bits below the flags are its address
    ///                     shifted right by three; otherwise they count the readers that hold it
    ///     HAS_WAITERS     a release that leaves nobody holding takes the queue's lock: threads
    ///                     wait in the queue
    ///     WRITER_WAITING  a writer among them: a new reader parks
    ///
    /// A flag set with nobody holding means that release is on its way.
    static constexpr u64 WRITER_ACTIVE = u64{1} << 63;
    static constexpr u64 HAS_WAITERS = u64{1} << 62;
    static constexpr u64 WRITER_WAITING = u64{1} << 61;
    static constexpr u64 HOLDERS_MASK = WRITER_WAITING - 1;
    static constexpr u32 WRITER_SHIFT = 3;

    /// The word of a lock |writer| holds and nobody waits for.
    [[nodiscard]]
    static auto held_by(task::Thread const *writer) -> u64 {
        return WRITER_ACTIVE | (reinterpret_cast<usize>(writer) >> WRITER_SHIFT);
    }

    /// The writer a word with WRITER_ACTIVE names.
    [[nodiscard]]
    static auto writer_of(u64 state) -> task::Thread * {
        return reinterpret_cast<task::Thread *>(
            static_cast<usize>((state & HOLDERS_MASK) << WRITER_SHIFT));
    }

    /// Takes the lock as |mode| says, or parks until a release hands it over, as one transaction.
    ///
    /// Post:
    ///   - the running thread holds the lock.
    auto acquire_slowpath(task::WaitMode mode) -> void;

    /// By the release that left nobody holding a lock threads wait for: gives it to those the
    /// policy puts first. |released| is how the releaser held it.
    auto serve_waiters(task::WaitMode released) -> void;

    gktl::Canary m_canary{this};
    std::atomic<u64> m_state{0};
    task::OwnedWaitQueue m_waiters;
    /// The writers among the queue's waiters.
    TA_GUARDED(m_waiters.get_lock()) usize m_queued_writers = 0;
};

struct RwLockPolicy {
    struct State {};

    using ValidationGuard = ::arch::AutoInterruptDisabler;

    static auto pre_validate(RwLock &, State &) -> void {}

    TA_ACQUIRE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(RwLock &lock, State &) -> bool {
        lock.acquire();
        return true;
    }

    TA_RELEASE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto release(RwLock &lock, State &) -> void {
        lock.release();
    }
};

LOCK_DEP_TRAITS(RwLock, lockdep::ValidationOptions::None)
auto lockdep_policy(RwLock *, lockdep::OptionTag<lockdep::NoOption> *) -> RwLockPolicy;

} // namespace ours::sync

#endif // #ifndef OURS_SYNC_RWLOCK_HPP
