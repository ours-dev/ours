/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_SYNC_MUTEX_HPP
#define OURS_SYNC_MUTEX_HPP 1

#include <ours/sync/config.hpp>
#include <ours/sync/priv/lock_name_storage.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/time/types.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <gktl/canary.hpp>
#include <lockdep/lock_policy.hpp>
#include <lockdep/lock_traits.hpp>
#include <ustl/option.hpp>

namespace ours::sync {
class TA_CAPABILITY("Mutex") Mutex: public priv::LockNameStorage<Mutex, LOCK_TRACING_ENABLED> {
    using Base = priv::LockNameStorage<Mutex, LOCK_TRACING_ENABLED>;
    using Self = Mutex;

  public:
    /// The word every path agrees on: the holder's address, null when nobody holds the Mutex, and
    /// three bits below it.
    ///
    ///     Contended  a release must take the queue's lock: threads wait in the queue, or one has
    ///                been woken and has not settled
    ///     Woken      one waiter has been taken off the queue and woken, and has neither taken the
    ///                Mutex nor parked again; while it is set a release wakes nobody
    ///     Handoff    the woken waiter found the Mutex held and claims the next release: no other
    ///                thread takes a free Mutex that has it
    ///
    /// Woken and Handoff are set only with Contended. No holder and Contended means Woken: a free
    /// Mutex that somebody waits for always has one of them coming.
    enum class State : usize {
        Available = 0,
        Contended = 0_bit,
        Handoff = 1_bit,
        Woken = 2_bit,

        Mask = Contended | Handoff | Woken,
    };
    USTL_ENABLE_INNER_ENUM_BITMASK(State);

    /// How long a contended acquire spins before it parks: long enough to cover a short critical
    /// section on another CPU, short against the cost of a park and a wake.
    constexpr static auto SPIN_MAX_DURATION = Duration(Microseconds(150));

    Mutex() = default;

    /// Waits until no release is still letting go of the queue's lock: see
    /// the definition.
    ~Mutex();

    TA_ACQUIRE() FORCE_INLINE
    auto acquire(Duration spining_duration = SPIN_MAX_DURATION) -> void;

    TA_RELEASE() auto release() -> void;

    /// Whether any thread holds this mutex. A snapshot: by the time the
    /// caller looks at the answer it may be stale, so it is for diagnostics
    /// and assertions, never for deciding whether to acquire.
    [[nodiscard]]
    auto is_locked() const -> bool;

    /// Asserts that the calling thread holds this mutex, and tells the thread-safety analysis so:
    /// for a lock reached through another object (a child mapping's aspace lock is the parent's) or
    /// taken by a caller the analysis does not follow. The assertion is checked in debug builds
    /// only; the claim to the analysis holds in every build.
    TA_ASSERT() auto assert_held() const -> void;

    auto holder() const -> task::Thread * {
        return get_holder_from(m_state.load(std::memory_order_relaxed));
    }

  protected:
    template <bool Enabled>
    struct TimesliceExtension;

    static auto get_holder_from(State state) -> task::Thread * {
        return reinterpret_cast<task::Thread *>(static_cast<usize>(state & ~State::Mask));
    }

    template <bool Enabled>
    auto acquire_common(Duration spining_duration, TimesliceExtension<Enabled>) -> bool;

    template <bool Enabled>
    auto acquire_slowpath(Duration spining_duration, task::Thread *curr,
                          TimesliceExtension<Enabled>) -> bool;

    /// Where a woken waiter stood in the queue; none for a thread that has not parked.
    using WokenFrom = ustl::Option<task::WaiterState::Place>;

    /// What one look under the queue's lock came to.
    enum class Attempt {
        /// This thread holds the Mutex.
        Taken,
        /// It parked and was woken to compete for it.
        Woken,
        /// Spin, or look again.
        Again,
        /// It could not park.
        CouldNotPark,
    };

    /// Takes the Mutex, or parks in its queue, as one transaction under |token|. |may_spin| says
    /// that there is spinning left to go back to instead of parking.
    auto take_or_park(task::Thread *curr, WokenFrom &woken_from, concurrent::ChainLockToken token,
                      bool may_spin) -> Attempt;

    /// Under the queue's lock, on a |state| that names no holder and that |curr| may take. False
    /// when the state moved or a lock on the way was held, and the Mutex is not |curr|'s.
    auto take_free_locked(task::Thread *curr, bool woken, State state) -> bool;

    auto try_release(task::Thread *) -> State;

    auto release_slowpath(task::Thread *, State) -> void;

    gktl::Canary m_canary{this};

  private:
    /// By a thread that took a free mutex: it is the owner, and runs here.
    auto record_initial_assigned_cpu() -> void;

    /// By a release that handed the mutex over: the new owner was put on |cpu|. Under the queue's
    /// lock, and after the new owner may have run; see the definition.
    auto record_handed_over_cpu(CpuNum cpu) -> void;

    auto reset_initial_assigned_cpu() -> void;

    /// How many attempts of a contended acquire or release, over all mutexes
    /// since boot, found a lock held by an older walk and began again. Read
    /// by the tests, which need to know the slow path gave way.
    static auto give_ways() -> u64;

    friend struct MutexTestAccess;

    std::atomic<State> m_state;
    /// The CPU the owner was on, or was woken onto, when it became the owner: a guess, as it may
    /// have moved since. INVALID_CPU_NUM from a release until the next owner is known. A contender
    /// that runs on this CPU does not spin, since the owner cannot run there while it does.
    std::atomic<CpuNum> m_cpunum;
    task::OwnedWaitQueue m_waiters;
};

template <>
struct Mutex::TimesliceExtension<true> {
    Duration value;
};

template <>
struct Mutex::TimesliceExtension<false> {};

/// Using a timeslice extension to avoid being preempted for time-sensitive tasks.
class TA_CAPABILITY("CriticalMutex") CriticalMutex: protected Mutex {
    using Base = Mutex;
    using Self = CriticalMutex;

  public:
  private:
};

struct MutexPolicy {
    struct State {};

    using ValidationGuard = ::arch::AutoInterruptDisabler;

    static auto pre_validate(Mutex &, State &) -> void {}

    TA_ACQUIRE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto acquire(Mutex &lock, State &) -> bool {
        lock.acquire();
        return true;
    }

    TA_RELEASE(lock)
    TA_NO_THREAD_SAFETY_ANALYSIS static auto release(Mutex &lock, State &) -> void {
        lock.release();
    }
};

LOCK_DEP_TRAITS(Mutex, lockdep::ValidationOptions::None)
auto lockdep_policy(Mutex *, lockdep::NoOption *) -> MutexPolicy;
LOCK_DEP_TRAITS(CriticalMutex, lockdep::ValidationOptions::None)

FORCE_INLINE
inline auto Mutex::acquire(Duration spining_duration) -> void {
    m_canary.verify<Self>();

    // acquire_common() answers true while the caller still does not hold the mutex (after a park
    // that could not happen), and false once it is this thread's.
    while (acquire_common(spining_duration, TimesliceExtension<false>{})) {
    }
}

} // namespace ours::sync

#endif // #ifndef OURS_SYNC_MUTEX_HPP