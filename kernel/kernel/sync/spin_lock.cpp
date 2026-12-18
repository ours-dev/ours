/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// The lock word holds UNLOCKED_STATE when free and one plus the holder's CPU number otherwise, so
/// acquiring is one compare-exchange of 0 -> one plus the calling CPU's number.
///
/// The wait reads instead of exchanging (test-and-test-and-set). A compare-exchange is a
/// read-modify-write that takes the cache line exclusively even when it decides not to write, so
/// waiters built of exchanges drag the line around a ring, none of their attempts can succeed, and
/// the holder's release write queues behind them: contention stretches the critical section, which
/// breeds more waiters. Waiting on a relaxed load leaves the line Shared on every waiter and the
/// interconnect quiet until the holder writes the release; then each re-reads, finds it free and
/// tries the exchange.
///
/// Preemption is left to the Guard callers wrap around the lock (the LOCKDEP_STATE_SAVER
/// declarations in spin_lock.hpp), so the lock itself is bare, and a Guard that names no option is
/// a compile error (lockdep_option_required()).
///
/// The exchange names its orders: Acquire on success pairs with the Release store in release(), and
/// Relaxed on failure, since nothing was acquired (the SeqCst default would put a full barrier on
/// the path that runs most).
///
/// Not fair: waiters leave the read loop together and race on the exchange, arrival order is not
/// recorded, and a core in a tight acquire/release loop can re-take the lock before anyone
/// re-reads, so a waiter can lose arbitrarily many rounds. Fairness means recording arrival, as a
/// ticket lock does, at the cost of the holder identity kept in the lock word.

#include <ours/mm/cpu_local.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/thread.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
#include <gktl/counter.hpp>

namespace {
GKTL_COUNTER(SP_SPINLOCK_NUM_HELD, "sync.spinlock.num_held");
} // namespace

namespace ours::sync {
namespace spinlock {
    namespace priv {
        auto disable_preemption() -> void {
            task::Thread::Current::preemption_state().disable_preemption();
        }

        auto enable_preemption() -> void {
            task::Thread::Current::preemption_state().enable_preemption();
        }

        auto note_lock_taken() -> void {
            SP_SPINLOCK_NUM_HELD.add(1);
        }

        auto note_lock_dropped() -> void {
            SP_SPINLOCK_NUM_HELD.add(-1);
        }
    } // namespace priv

    constexpr static auto UNLOCKED_STATE = 0u;

    /// The state the word takes when `cpu` holds the lock: one plus the CPU number, so zero stays
    /// free to name "unlocked".
    constexpr static auto holder_state(CpuNum cpu) -> usize {
        return usize(cpu) + 1;
    }

    template <Option Options>
    SpinLock<Options>::~SpinLock() {
        DEBUG_ASSERT(!is_locked());
    }

    template <Option Options>
    auto SpinLock<Options>::do_lock(usize holder) -> bool {
        // strong, not weak: weak may fail spuriously on a free lock, and try_acquire's caller has
        // no loop to absorb that. Reset every call: a failed exchange writes the observed value
        // back into old_state, so reusing it would compare against the last holder's state.
        usize old_state = UNLOCKED_STATE;
        if (!m_lockval.compare_exchange_strong(old_state, holder, std::memory_order_acquire,
                                               std::memory_order_relaxed)) {
            return false;
        }

        SP_SPINLOCK_NUM_HELD.add(1);
        return true;
    }

    template <Option Options>
    auto SpinLock<Options>::try_acquire() -> bool {
        return do_lock(holder_state(mm::CpuLocal::current_cpu()));
    }

    template <Option Options>
    auto SpinLock<Options>::acquire() -> void {
        // The ownership token is the running CPU, read out of its per-CPU unit; the boot CPU reads
        // as CPU 0 before that unit is attached, so nothing here needs Thread::Current.
        // Re-acquiring from the holder's own CPU can never succeed; trap instead of spinning for
        // ever.
        DEBUG_ASSERT(!is_held());

        while (!do_lock(holder_state(mm::CpuLocal::current_cpu()))) {
            // Test-and-test-and-set: wait on a load, not on the exchange. The hint comes first
            // because the exchange just failed, so the lock is certainly held.
            do {
                arch::spin_hint();
            } while (m_lockval.load(std::memory_order_relaxed) != UNLOCKED_STATE);
        }

        assert_held();
    }

    template <Option Options>
    auto SpinLock<Options>::release() -> void {
        assert_held();

        SP_SPINLOCK_NUM_HELD.add(-1);

        m_lockval.store(UNLOCKED_STATE, std::memory_order_release);
    }

    template <Option Options>
    auto SpinLock<Options>::is_locked() const -> bool {
        // Only observes the state, so relaxed.
        return m_lockval.load(std::memory_order_relaxed) != UNLOCKED_STATE;
    }

    template <Option Options>
    auto SpinLock<Options>::is_held() const -> bool {
        return holder_state(mm::CpuLocal::current_cpu()) ==
               m_lockval.load(std::memory_order_relaxed);
    }

    template <Option Options>
    auto SpinLock<Options>::assert_held() const -> void {
        ASSERT(m_lockval.load(std::memory_order_relaxed) ==
               holder_state(mm::CpuLocal::current_cpu()));
    }

    template <Option Options>
    auto SpinLock<Options>::num_held() -> usize {
        return SP_SPINLOCK_NUM_HELD.sum_across_all_cpus();
    }

    template <Option Options>
    auto SpinLock<Options>::num_held_cpu() -> usize {
        return SP_SPINLOCK_NUM_HELD.get();
    }

    template class SpinLock<DEFAULT_OPTIONS>;
    template class SpinLock<MONITORED_OPTIONS>;
    template class SpinLock<NO_TRACE_OPTIONS>;

} // namespace spinlock
} // namespace ours::sync
