#include <ours/lockdep.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <concurrent/chain_lock.hpp>
#include <gktl/counter.hpp>
#include <gktl/defer.hpp>
#include <kconcurrent/chain_lock_transaction.hpp>
#include <ustl/option.hpp>

using ours::mm::CpuLocal;
using ours::task::Thread;

namespace ours::sync {
// The state word keeps three bits below the holder's address.
static_assert(alignof(Thread) >= 8);

namespace {
    // Each acquire that did not find its Mutex free, and how long it took until it had it.
    GKTL_COUNTER(MUTEX_CONTENDED, "sync.mutex.contended");
    GKTL_COUNTER_DEFINE_EX(MUTEX_WAIT_NS, "sync.mutex.wait_ns", Sum, Nanoseconds, Monotonic);

    /// Mutex::give_ways().
    std::atomic<u64> GIVE_WAYS{0};

    using Transaction = kconcurrent::ChainLockTransaction;

    /// One attempt of a contended acquire or release found a lock held by an
    /// older walk.
    auto count_give_way() -> void {
        GIVE_WAYS.fetch_add(1, std::memory_order_relaxed);
    }
} // namespace

/// The release of a contended mutex publishes the new state and wakes a
/// waiter, and only then lets go of the queue's lock; the woken thread may by
/// then have taken the mutex and released it by its fast path, which never
/// touches the queue, and whoever destroys it next could free the queue under
/// that release. So the mutex is not gone until its queue's lock is free. The
/// same holds for a release that publishes Available and then lets go of the
/// lock.
///
/// The fence makes what that release wrote, before it let go, visible to what
/// destroys the queue afterwards: the read of the lock word does not order
/// anything by itself.
Mutex::~Mutex() {
    m_canary.verify<Self>();
    auto const &queue_lock = m_waiters.get_lock().lock();
    while (queue_lock.is_locked()) {
        arch::spin_hint();
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    DEBUG_ASSERT(m_state.load(std::memory_order_relaxed) == State::Available,
                 "a mutex is destroyed while it is held or a thread is on its way to it");
}

auto Mutex::give_ways() -> u64 {
    return GIVE_WAYS.load(std::memory_order_relaxed);
}
FORCE_INLINE
auto Mutex::record_initial_assigned_cpu() -> void {
    m_cpunum.store(Cpu::id(), std::memory_order_relaxed);
}

/// The new owner may have run already, let go again and left the mutex to a thread that found it
/// free, all by the fast paths, which the queue's lock does not hold back. So the CPU is written
/// only where nothing has been since release() reset it: whoever took the mutex free says where it
/// is itself, and what it says stands, whichever of the two comes first. A second hand-off cannot
/// come between, because it needs the queue's lock.
FORCE_INLINE
auto Mutex::record_handed_over_cpu(CpuNum const cpu) -> void {
    auto unknown = INVALID_CPU_NUM;
    auto _ = m_cpunum.compare_exchange_strong(unknown, cpu, std::memory_order_relaxed);
}

FORCE_INLINE
auto Mutex::reset_initial_assigned_cpu() -> void {
    m_cpunum.store(INVALID_CPU_NUM, std::memory_order_relaxed);
}

template <bool TimesliceExtensionEnabled>
auto Mutex::acquire_common(Duration spining_duration,
                           TimesliceExtension<TimesliceExtensionEnabled> timeslice_extension)
    -> bool {
    auto const current_thread = Thread::Current::get();
    // The bare thread pointer, with no flag bits: the fast path takes only a
    // mutex that nobody holds, waits for or is on the way to, and leaves it so
    // that try_release() can take the fast path back out. A free mutex with
    // bits is taken under the queue's lock (take_free_locked()).
    auto const new_mutex_state = static_cast<State>(reinterpret_cast<usize>(current_thread));

    {
        if constexpr (TimesliceExtensionEnabled) {
            current_thread->preemption_state().set_timeslice_extension(timeslice_extension.value);
        }

        /// First attempt to acquire this mutex.
        auto old_mutex_state = State::Available;
        if (m_state.compare_exchange_weak(old_mutex_state, new_mutex_state,
                                          std::memory_order_acquire, std::memory_order_relaxed)) {
            record_initial_assigned_cpu();

            return false;
        }

        if constexpr (TimesliceExtensionEnabled) {
            current_thread->preemption_state().cancel_timeslice_extension();
        }
    }

    return acquire_slowpath(spining_duration, current_thread, timeslice_extension);
}

/// Contended acquire: spin, then look under the queue's lock, where the
/// Mutex is taken or the thread parks. A release leaves the Mutex free and
/// wakes the head of the queue, so a thread that comes back from the park
/// competes with those that never parked, and does this again from the spin.
/// The second time it claims the next release as soon as it finds the Mutex
/// held, which bounds how often it can be passed over: that release reserves
/// the Mutex for it, or, if it has parked again, hands it to the head of the
/// queue.
template <bool TimesliceExtensionEnabled>
TA_NO_THREAD_SAFETY_ANALYSIS auto
Mutex::acquire_slowpath(Duration spining_duration, task::Thread *current_thread,
                        TimesliceExtension<TimesliceExtensionEnabled> timeslice_extension) -> bool {
    // Bare: what a state of all zeroes is replaced with.
    auto const bare = static_cast<State>(reinterpret_cast<usize>(current_thread));

    // A thread that holds the mutex already would park in its own queue for
    // good, and take the queue's weight away from itself on the way (the
    // park lets go of an owner that is the thread parking). The read cannot
    // be stale in the way that matters: the state names this thread only by
    // its own acquire, or by a hand-off published before it was woken, which
    // the PI lock it was woken under orders before this read; and the write
    // that ended its last hold was its own release.
    DEBUG_ASSERT(holder() != current_thread, "a thread acquires a mutex it already holds");

    task::AutoPreemptDisabler preempt_disabler{task::AutoPreemptDisabler::Defer};
    if constexpr (TimesliceExtensionEnabled) {
        preempt_disabler.disable();
    }

    // False: the caller need not try again (acquire()).
    auto const acquired = [&]() -> bool {
        if constexpr (TimesliceExtensionEnabled) {
            current_thread->preemption_state().set_timeslice_extension(timeslice_extension.value);
        }
        return false;
    };

    WokenFrom woken_from;
    auto const spin_start = time::SteadyClock::now();
    DEBUG_ASSERT(spin_start.time_since_epoch() != Duration::zero(),
                 "a mutex is contended before the steady clock runs");
    auto const count = gktl::defer([spin_start] {
        MUTEX_CONTENDED.add(1);
        MUTEX_WAIT_NS.add((time::SteadyClock::now() - spin_start).count());
    });
    auto spin_until = spin_start + spining_duration;
    while (true) {
        // The adaptive spin: keep looking on the bet that the holder is running
        // on another CPU and about to let go, which is far cheaper than parking
        // and being woken. Threads that wait in the queue do not end it: the
        // release leaves the Mutex free for whoever is running.
        do {
            auto state = m_state.load(std::memory_order_relaxed);
            if (state == State::Available) {
                if (m_state.compare_exchange_weak(state, bare, std::memory_order_acquire,
                                                  std::memory_order_relaxed)) {
                    record_initial_assigned_cpu();
                    return acquired();
                }
                continue;
            }
            // Free, with bits: the queue's lock decides whose it is.
            if (get_holder_from(state) == nullptr) {
                break;
            }
            if (woken_from) {
                // The claim. A compare-exchange, so that it lands on the very
                // hold it was made against or not at all.
                if (!(state & State::Handoff) &&
                    !m_state.compare_exchange_weak(state, state | State::Handoff,
                                                   std::memory_order_relaxed)) {
                    continue;
                }
            } else if (!!(state & State::Handoff)) {
                break;
            }

            // A holder on this CPU cannot run while this thread spins.
            if (Cpu::id() == m_cpunum.load(std::memory_order_relaxed)) {
                break;
            }

            if constexpr (TimesliceExtensionEnabled) {
                if (task::RescheduleRequest::is_raised()) {
                    preempt_disabler.enable();
                    preempt_disabler.disable();
                }
            }

            arch::spin_hint();
        } while (time::SteadyClock::now() < spin_until);

        switch (take_or_park(current_thread, woken_from, time::SteadyClock::now() < spin_until)) {
            case Attempt::Taken:
                return acquired();
            case Attempt::Woken:
                spin_until = time::SteadyClock::now() + spining_duration;
                break;
            case Attempt::Again:
                break;
            case Attempt::CouldNotPark:
                // Not acquired, and the caller retries.
                return true;
        }
    }
}

/// One transaction: this thread's PI lock, the queue's, then (in the park) the
/// holder's chain, the direction a walk goes, from a thread to the queue it
/// waits in to that queue's owner. Each lock but the first is given up to an
/// older walk that holds it and may be waiting for one this thread holds; the
/// first is waited for, with nothing else held. Interrupts and preemption are
/// off in an attempt and from a park's last unlock to its switch, and as the
/// caller had them between two attempts.
///
/// Whether to take or to park is decided under the queue's lock, which the
/// release that wakes holds while it decides what to publish: a release
/// cannot fall between the look and the enqueue.
TA_NO_THREAD_SAFETY_ANALYSIS
auto Mutex::take_or_park(task::Thread *current_thread, WokenFrom &woken_from, bool const may_spin)
    -> Attempt {
    // What an attempt came to when it ended without queuing the thread.
    ustl::Option<Attempt> settled;
    auto const attempt =
        [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<ustl::Option<Status>> {
        auto &pi_lock = current_thread->get_pi_lock().lock();
        auto &queue_lock = m_waiters.get_lock().lock();

        ChainGuard pi_guard{pi_lock};
        if (auto const result = queue_lock.acquire_in_chain();
            result != ChainSpinLock::Result::Ok) {
            DEBUG_ASSERT(result == ChainSpinLock::Result::Backoff,
                         "a thread does not park in a queue it holds");
            count_give_way();
            return Transaction::Action::Backoff;
        }

        bool const woken = woken_from.is_some();
        auto state = m_state.load(std::memory_order_relaxed);
        while (true) {
            auto *const owner = get_holder_from(state);
            if (owner == nullptr) {
                if (!woken && !!(state & State::Handoff)) {
                    // Reserved for the woken waiter: park, with no holder to name.
                    break;
                }
                // Taken again as the new holder's, in the order a walk takes it.
                pi_guard.release();
                auto const taken = take_free_locked(current_thread, woken, state);
                queue_lock.release();
                if (taken) {
                    record_initial_assigned_cpu();
                    settled = ustl::some(Attempt::Taken);
                    return ustl::some(Status::Ok);
                }
                count_give_way();
                return Transaction::Action::Backoff;
            }

            // Held, and there may be spinning left to go back to. A woken waiter
            // claims before it goes: one that only ever found the Mutex held here
            // would otherwise never claim it.
            bool const spins_on = may_spin && (woken || !(state & State::Handoff)) &&
                                  Cpu::id() != m_cpunum.load(std::memory_order_relaxed);
            auto wanted = state;
            if (woken) {
                wanted |= State::Handoff;
            } else if (!spins_on) {
                // What sends the holder's release through this lock, where it
                // finds this thread queued, and what keeps the holder the holder,
                // and alive, until it takes this lock: its PI lock is about to be
                // taken through the pointer in the state word.
                wanted |= State::Contended;
            }
            // A CAS loop, because the holder's fast release takes no lock.
            if (wanted != state &&
                !m_state.compare_exchange_weak(state, wanted, std::memory_order_acq_rel,
                                               std::memory_order_relaxed)) {
                continue;
            }
            state = wanted;
            if (spins_on) {
                queue_lock.release();
                settled = ustl::some(Attempt::Again);
                return ustl::some(Status::Ok);
            }
            break;
        }

        // The holder's chain, and the old owner of the queue's if that is someone
        // else. On a lock an older walk holds, everything goes back and the
        // transaction begins again; Contended stays set, which costs the holder
        // one release through the slow path that finds nobody to wake.
        auto const locked =
            m_waiters.lock_for_park_and_assign_owner_locked(current_thread, get_holder_from(state));
        if (!locked) {
            queue_lock.release();
            count_give_way();
            return Transaction::Action::Backoff;
        }
        Transaction::finalize();

        task::WaiterState::Place place{};
        task::WaiterState::Place const *kept = nullptr;
        if (woken) {
            // No longer on its way. Only now that the park cannot be turned back:
            // until this thread is queued, no release can look, for the queue's
            // lock is held. Nothing else writes the word meanwhile, with Contended
            // set and this thread the only one that claims.
            [[maybe_unused]]
            auto const before =
                m_state.exchange((state & ~State::Woken) | State::Contended | State::Handoff,
                                 std::memory_order_release);
            DEBUG_ASSERT(before == state, "a woken waiter's Mutex changed under the queue's lock");
            place = *woken_from;
            kept = &place;
        }

        return m_waiters.park_and_assign_owner_locked(current_thread, time::Deadline::infinite(),
                                                      *locked, task::Interruptible::No, kept);
    };

    auto const status =
        task::OwnedWaitQueue::park(current_thread, time::Deadline::infinite(), attempt);
    if (settled) {
        return *settled;
    }
    if (status != Status::Ok) {
        return Attempt::CouldNotPark;
    }

    // Parked and woken. A release that hands over names the new holder before it wakes it, and
    // nothing else names a thread that is in no hold of the Mutex.
    if (holder() == current_thread) {
        return Attempt::Taken;
    }
    woken_from = ustl::some(current_thread->waiter_state().place());
    return Attempt::Woken;
}

/// The queue gets its owner before the state names the holder: a lock on the
/// way may refuse, and then nothing has been written. With waiters in the
/// queue Contended is set and the Mutex free, so nothing moves the state under
/// this lock; without them it may be all zeroes and go to a fast path first.
///
/// A thread that waited takes the bits away with it, all but Contended for
/// those still queued. One that did not leaves them: the woken waiter is still
/// on its way.
TA_NO_THREAD_SAFETY_ANALYSIS
auto Mutex::take_free_locked(task::Thread *current_thread, bool const woken, State state) -> bool {
    auto new_mutex_state = static_cast<State>(reinterpret_cast<usize>(current_thread));
    if (!woken) {
        new_mutex_state |= state & (State::Contended | State::Woken);
    } else if (!m_waiters.is_empty()) {
        new_mutex_state |= State::Contended;
    }

    // What the queued weigh reaches the holder, as if they had parked behind
    // it.
    if (!m_waiters.is_empty() && !m_waiters.assign_owner_locked(current_thread)) {
        return false;
    }

    auto const taken = m_state.compare_exchange_strong(
        state, new_mutex_state, std::memory_order_acquire, std::memory_order_relaxed);
    DEBUG_ASSERT(taken || m_waiters.is_empty(), "a queued Mutex changed under the queue's lock");
    return taken;
}

/// The uncontended release: the bare owner pointer back to Available.
///
/// Strong, not weak. A spurious failure would send the caller into
/// release_slowpath() with the bare pointer as the "observed" state, and the
/// publish there -- a CAS expecting exactly that value -- would panic the
/// moment a contender had set Contended in the meantime.
///
/// Release on success, so the critical section's stores are visible to
/// whoever acquires next; acquire on failure, so the slow path starts from
/// the state the contender published. The old orders were acquire/relaxed,
/// which let the critical section leak past the unlock on any machine
/// weaker than x86.
auto Mutex::try_release(Thread *current_thread) -> State {
    auto old_mutex_state = static_cast<State>(reinterpret_cast<usize>(current_thread));
    if (m_state.compare_exchange_strong(old_mutex_state, State::Available,
                                        std::memory_order_release, std::memory_order_acquire)) {
        return State::Available;
    }

    return old_mutex_state;
}

/// What a release leaves behind, decided under the queue's lock:
///
///     Woken  Handoff  published                                   woken
///     no     no       free, Contended, Woken                      the head, to compete
///     yes    no       free, Contended, Woken                      nobody
///     yes    yes      free, Contended, Woken, Handoff (reserved)  nobody
///     no     yes      the head as holder                          the head, as owner
///
/// With nobody queued and nobody on the way, free and no bits.
///
/// One transaction: the queue's lock under a token kept from one attempt to
/// the next, then this thread's chain as the queue's owner (it is running, so
/// the chain is this thread alone), then the PI lock of the waiter at the
/// front. With every lock the change writes held, the new state is published,
/// and then the queue changes: the edge to this thread goes, the woken
/// thread's edge into the queue goes, and on a hand-off the queue's edge to it
/// comes, carrying what the rest still waiting weigh, before it is woken.
/// Otherwise the queue has no owner until the Mutex is taken.
///
/// The woken thread is made runnable last, once it is out of the queue in every
/// figure: it takes no lock back on waking, so nothing of it is written after
/// that. The queue's lock goes last, after which nothing here touches the mutex
/// (see ~Mutex()).
TA_NO_THREAD_SAFETY_ANALYSIS
auto Mutex::release_slowpath(Thread *current_thread, State old_mutex_state) -> void {
    DEBUG_ASSERT(get_holder_from(old_mutex_state) == current_thread,
                 "a mutex is released by the thread that holds it");
    auto &default_hook = task::OwnedWaitQueue::default_wake_hook();

    // Writes |set|, and those of |kept| that the state has by then. The one
    // write that can come between is the woken waiter's claim; a state with
    // another holder is corruption, not a race to retry. Release-ordered for
    // the same reason try_release() is.
    auto const publish = [&](State const set, State const kept) {
        while (!m_state.compare_exchange_strong(old_mutex_state, set | (old_mutex_state & kept),
                                                std::memory_order_release,
                                                std::memory_order_relaxed)) {
            if (get_holder_from(old_mutex_state) != current_thread) [[unlikely]] {
                panic("Mutex state changed under its release");
            }
        }
    };

    // Interrupts off because the queue's lock is a spin lock the timeout
    // handler can take from interrupt context. Preemption off from the
    // publish to the wake: between the two the mutex is waited for by a thread
    // nobody has woken yet, and after a hand-off held by it. It also keeps the
    // woken thread, and the one this thread's lost weight may now let ahead of
    // it, from preempting it while it holds the locks.
    auto const attempt = [&]() TA_NO_THREAD_SAFETY_ANALYSIS -> Transaction::Result<> {
        ChainGuard const queue_guard{m_waiters.get_lock().lock()};
        old_mutex_state = m_state.load(std::memory_order_relaxed);
        // Stable under the lock: only the woken waiter clears it, holding it.
        bool const on_its_way = !!(old_mutex_state & State::Woken);
        usize max_wake = 1;
        if (on_its_way) {
            max_wake = 0;
        }
        auto threads =
            m_waiters.lock_for_wake_operation_locked<Thread::UnparkList>(max_wake, default_hook);
        if (!threads) {
            count_give_way();
            return Transaction::Action::Backoff;
        }

        Transaction::finalize();

        auto option = task::OwnedWaitQueue::WakeOption::None;
        if (on_its_way) {
            publish(State::Contended | State::Woken, State::Handoff);
        } else if (threads->empty()) {
            publish(State::Available, State::Available);
        } else if (!!(old_mutex_state & State::Handoff)) {
            // The thread to wake is still in the queue until the wake, so it
            // is counted there.
            auto *const new_owner = &*threads->front();
            auto new_mutex_state = static_cast<State>(reinterpret_cast<usize>(new_owner));
            if (m_waiters.size() > 1) {
                new_mutex_state |= State::Contended;
            }
            publish(new_mutex_state, State::Available);
            option = task::OwnedWaitQueue::WakeOption::AssignOwner;
        } else {
            publish(State::Contended | State::Woken, State::Available);
        }

        auto const woken_onto =
            m_waiters.wake_threads_locked(ustl::move(*threads), default_hook, option);
        // Known only from the wake, which picks the CPU. A contender on that
        // CPU would otherwise spin in the way of the holder it waits for; and
        // the releaser itself may be that contender, before the new holder has
        // run at all. A thread woken to compete holds nothing.
        if (option == task::OwnedWaitQueue::WakeOption::AssignOwner) {
            record_handed_over_cpu(woken_onto);
        }
        return Transaction::Done{};
    };
    Transaction::until_done(lockdep::IrqSaveAndPreemptDisable{}, attempt);
}

auto Mutex::is_locked() const -> bool {
    return holder() != nullptr;
}

auto Mutex::assert_held() const -> void {
    DEBUG_ASSERT(holder() == Thread::Current::get(), "the calling thread does not hold this mutex");
}

auto Mutex::release() -> void {
    m_canary.verify<Self>();

    reset_initial_assigned_cpu();

    auto const current_thread = Thread::Current::get();
    if (auto const old_mutex_state = try_release(current_thread);
        old_mutex_state != State::Available) {
        release_slowpath(current_thread, old_mutex_state);
    }
}

template auto Mutex::acquire_common(Duration, TimesliceExtension<false>) -> bool;
template auto Mutex::acquire_common(Duration, TimesliceExtension<true>) -> bool;

} // namespace ours::sync
