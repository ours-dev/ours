/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_RWLOCK_HPP
#define OURS_SYNC_RWLOCK_HPP 1

#include <ours/compiler.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/sync/types.hpp>
#include <ours/task/types.hpp>
#include <ours/task/wait_queue.hpp>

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
/// Uncontended fast paths are one atomic operation on `m_state`, with no spin lock. Contended
/// callers park on separate reader and writer wait queues serialized by `m_slow_lock`; while a
/// writer is queued (`WRITER_WAITING`), newly arriving readers take the slow path.
///
/// Neither side starves the other. A releasing writer gives the lock to the readers that wait: they
/// wake holding it. A woken writer takes the lock itself, and until it has, `WRITER_WAITING` stays
/// set so no new reader gets in ahead of it, while another writer still may.
class TA_CAPABILITY("RwLock") RwLock final {
    using Self = RwLock;

  public:
    RwLock() = default;
    ~RwLock() = default;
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
        return static_cast<usize>(m_state.load(std::memory_order_relaxed) & READER_MASK);
    }

  private:
    static constexpr u64 WRITER_ACTIVE = u64{1} << 63;
    static constexpr u64 HAS_WAITERS = u64{1} << 62;
    static constexpr u64 WRITER_WAITING = u64{1} << 61;
    static constexpr u64 READER_MASK = (u64{1} << 61) - 1;

    /// How the hold that brought release_wake_slowpath() was taken.
    enum class Held : u8 {
        Exclusive,
        Shared,
    };

    auto acquire_exclusive_slowpath() -> void;
    auto acquire_shared_slowpath() -> void;
    auto release_wake_slowpath(Held released) -> void;

    [[nodiscard]]
    TA_REQUIRES(m_slow_lock) auto waiter_bits_locked() -> u64;

    /// The state word's bits for who waits.
    [[nodiscard]]
    static auto waiter_bits(bool has_writers, bool has_readers) -> u64;

    gktl::Canary m_canary{this};
    std::atomic<u64> m_state{0};
    std::atomic<task::Thread *> m_writer{nullptr};
    lockdep::Lock<SpinLock> m_slow_lock{lockdep::lock_class<struct RwLockSlowLock>()};
    task::WaitQueue m_reader_waiters;
    task::WaitQueue m_writer_waiters;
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
auto lockdep_policy(RwLock *, lockdep::NoOption *) -> RwLockPolicy;

} // namespace ours::sync

#endif // #ifndef OURS_SYNC_RWLOCK_HPP
