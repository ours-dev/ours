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
#include <ustl/option.hpp>

using ours::mm::CpuLocal;
using ours::task::Thread;

namespace ours::sync {
namespace {
    /// Mutex::give_ways().
    std::atomic<u64> GIVE_WAYS{0};

    /// One attempt of a contended acquire or release found a lock held by an
    /// older walk and let go of everything it held.
    auto give_way() -> void {
        GIVE_WAYS.fetch_add(1, std::memory_order_relaxed);
        arch::spin_hint();
    }
} // namespace

/// The release of a contended mutex hands the mutex to its new owner and wakes
/// it, and only then lets go of the queue's lock; the woken thread may by then
/// have released the mutex by its fast path, which never touches the queue,
/// and whoever destroys it next could free the queue under that release. So
/// the mutex is not gone until its queue's lock is free. The same holds for a
/// release that publishes Available and then lets go of the lock.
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
    DEBUG_ASSERT(holder() == nullptr, "a mutex is destroyed while it is held");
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
    // The bare thread pointer, with no flag bits. Contended means "a waiter
    // may be queued" and is written only under the wait-queue lock, by a
    // contender on its way to park (acquire_slowpath) or by the releaser
    // handing off (release_slowpath). An uncontended acquire leaves it
    // clear, which is what lets try_release() take the fast path back out.
    //
    // This used to OR Contended in on every acquire. try_release() expects
    // the bare pointer, so its CAS failed every time and every release took
    // the queue lock; and a spinner in acquire_slowpath() saw Contended on
    // an uncontended mutex and gave up spinning at once.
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

template <bool TimesliceExtensionEnabled>
TA_NO_THREAD_SAFETY_ANALYSIS auto
Mutex::acquire_slowpath(Duration spining_duration, task::Thread *current_thread,
                        TimesliceExtension<TimesliceExtensionEnabled> timeslice_extension) -> bool {
    // Bare, for the same reason as in acquire_common(): whoever takes the
    // mutex here takes it without a queue behind it.
    auto const new_mutex_state = static_cast<State>(reinterpret_cast<usize>(current_thread));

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

    // The adaptive spin: keep retrying for |spining_duration| on the bet that
    // the owner is running on another CPU and about to let go, which is far
    // cheaper than parking and being woken. The loop below cuts the bet off
    // early when it is plainly lost -- somebody already queued, or the owner
    // last seen on this very CPU.
    //
    // The deadline used to be `now_ticks` itself, with a FIXME, so the loop
    // body ran exactly once and every contended acquire went straight to the
    // park. It is taken on the steady clock's time rather than in raw ticks:
    // there is no duration-to-ticks conversion to build it with, and a tick
    // count means nothing across a clock-source switch. Reading now() per
    // iteration costs a multiply, which is noise next to a spin hint.
    //
    // Before the first clock source enrolls, the steady clock reads zero and
    // stays there (Clock::time_of), so a deadline on it would never arrive
    // and the loop would spin for as long as the owner held on. Skip the spin
    // then: one attempt, then the park, which is what every acquire did
    // before the deadline was fixed.
    auto const spin_start = time::SteadyClock::now();
    auto spin_until = spin_start;
    if (spin_start.time_since_epoch() != Duration::zero()) {
        spin_until += spining_duration;
    }

    do {
        auto old_mutex_state = State::Available;
        if (m_state.compare_exchange_weak(old_mutex_state, new_mutex_state,
                                          std::memory_order_acquire, std::memory_order_relaxed)) {
            record_initial_assigned_cpu();

            if constexpr (TimesliceExtensionEnabled) {
                return current_thread->preemption_state().set_timeslice_extension(
                    timeslice_extension.value);
            }
            return false;
        }

        if (!!(old_mutex_state & State::Contended)) {
            // Somebody has already given up spinning and queued (or is about
            // to, under the queue lock). The owner will hand the mutex to the
            // head of that queue, not to whoever spins, so spinning further
            // only burns this CPU: once the first spinner has reached its
            // deadline and queued, every other spinner blocks too.
            break;
        }

        auto const curr_cpu = Cpu::id();
        if (curr_cpu == m_cpunum.load(std::memory_order_relaxed)) {
            break;
        }

        if constexpr (TimesliceExtensionEnabled) {
            if (current_thread->preemption_state().has_preempt_request()) {
                preempt_disabler.enable();
                // Give current CPU a chance to reschedule.
                preempt_disabler.disable();
            }
        }

        arch::spin_hint();
    } while (time::SteadyClock::now() < spin_until);

    // Every exit above either returned false on a successful CAS or broke out
    // to here: contended by another thread, self-owned, or the spin deadline
    // passed. None of those acquired the mutex. What happens next -- take it
    // after all, or queue for it -- is decided under the wait queue's lock,
    // the one release_slowpath() holds while it chooses between handing off
    // and publishing Available.
    //
    // It used to be decided outside that lock: the failed CAS above was the
    // last look at m_state, and park_and_assign_owner() then enqueued under a
    // lock it took by itself. A release landing between the two found the
    // queue empty and published Available; this thread then queued on a mutex
    // nobody held and nobody would release, and slept for good.
    //
    // One transaction, under a token kept from one attempt to the next: this
    // thread's PI lock, the queue's, then (in the park) the owner's chain, the
    // direction a walk goes, from a thread to the queue it waits in to that
    // queue's owner. Each lock but the first is given up to an older walk
    // that holds it and may be waiting for one this thread holds; the first
    // is waited for, with nothing else held. Interrupts and preemption off
    // for the whole of it, as a Guard taking the PI lock
    // IrqSaveAndPreemptDisable would leave them, because the park carries the
    // PI lock into reschedule_common().
    arch::AutoInterruptDisabler const irq_off;
    task::AutoPreemptDisabler const preempt_off;
    auto const token = concurrent::ChainLockTokenGenerator::next();
    auto &pi_lock = current_thread->get_pi_lock().lock();
    auto &queue_lock = m_waiters.get_lock().lock();
    while (true) {
        pi_lock.acquire_first_in_chain(token);
        if (auto const result = queue_lock.acquire_in_chain(token);
            result != ChainSpinLock::Result::Ok) {
            DEBUG_ASSERT(result == ChainSpinLock::Result::Backoff,
                         "a thread does not park in a queue it holds");
            pi_lock.release();
            give_way();
            continue;
        }

        // Contended is written only under this lock -- set by contenders
        // here, taken out by the owner's release_slowpath() -- so a waiter
        // that finds it set has nothing to write. Otherwise there are two
        // cases, and the loop only re-runs when a CAS loses to a fast-path
        // acquire or release that changed m_state under it:
        //
        //  - Available: the owner released after the CAS above failed.
        //    Nobody can be queued behind that (a queued waiter implies
        //    Contended), so take the mutex rather than park waiting for a
        //    release that already happened.
        //  - Held: set Contended on it. That is what sends the owner's
        //    release down the slow path, where it will find this thread
        //    queued, and what keeps the owner the owner, and alive, until
        //    it takes this lock: the owner's PI lock is about to be taken
        //    through the pointer in the state word.
        //
        // A CAS loop rather than one fetch_or of Contended followed by
        // storing the owner if the old value was free: State is an enum,
        // which std::atomic gives no fetch_or, and the CAS also never shows
        // other CPUs an ownerless Contended in between.
        auto old_mutex_state = m_state.load(std::memory_order_relaxed);
        bool taken = false;
        while (!(old_mutex_state & State::Contended)) {
            if (State::Available == old_mutex_state) {
                if (m_state.compare_exchange_weak(old_mutex_state, new_mutex_state,
                                                  std::memory_order_acquire,
                                                  std::memory_order_relaxed)) {
                    taken = true;
                    break;
                }
            } else if (m_state.compare_exchange_weak(
                           old_mutex_state, old_mutex_state | State::Contended,
                           std::memory_order_acq_rel, std::memory_order_relaxed)) {
                break;
            }
        }

        if (taken) {
            queue_lock.release();
            pi_lock.release();
            record_initial_assigned_cpu();

            if constexpr (TimesliceExtensionEnabled) {
                return current_thread->preemption_state().set_timeslice_extension(
                    timeslice_extension.value);
            }
            return false;
        }

        // The owner's chain, and the old owner of the queue's if that is
        // someone else. On a lock an older walk holds, everything goes back
        // and the transaction begins again; Contended stays set, which costs
        // the owner one release through the slow path that finds nobody to
        // wake.
        auto *const owner = get_holder_from(old_mutex_state);
        auto const locked = m_waiters.lock_for_park_and_assign_owner_locked(current_thread, owner);
        if (!locked) {
            queue_lock.release();
            pi_lock.release();
            give_way();
            continue;
        }

        auto const status = m_waiters.park_and_assign_owner_locked(
            current_thread, time::Deadline::infinite(), *locked, task::Interruptible::No);
        // Held again on the way back from the park.
        pi_lock.release();

        // Held on return when the park went through, and not by racing for it
        // again: release_slowpath() publishes the woken thread as the new
        // owner *before* waking it, so this is a hand-off. Re-testing m_state
        // here would be a second acquisition attempt against a mutex this
        // thread already owns. A park that could not happen answers "not
        // acquired", and the caller retries.
        return Status::Ok != status;
    }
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

/// Picks the new owner and hands the mutex to it, as one transaction: the
/// queue's lock under a token kept from one attempt to the next, then this
/// thread's chain as the queue's owner (it is running, so the chain is this
/// thread alone), then the PI lock of the waiter at the front. With every lock
/// the hand-off writes held, the new state is published, and then the queue
/// changes hands in one step: the edge to this thread goes, the woken thread's
/// edge into the queue goes, and the queue's edge to the woken thread comes,
/// carrying what the rest still waiting weigh, before the thread is woken.
/// Nobody sees the queue without an owner while somebody still waits in it.
///
/// The woken thread is woken with its PI lock held, which is what keeps it
/// from running before it is the owner in every figure; the queue's lock goes
/// last, after which nothing here touches the mutex (see ~Mutex()).
TA_NO_THREAD_SAFETY_ANALYSIS
auto Mutex::release_slowpath(Thread *current_thread, State old_mutex_state) -> void {
    DEBUG_ASSERT(get_holder_from(old_mutex_state) == current_thread,
                 "a mutex is released by the thread that holds it");
    auto &default_hook = task::OwnedWaitQueue::default_wake_hook();

    // The CAS is a consistency check as much as a store: with the queue lock
    // held, nothing but this owner may change a Contended state, so a
    // mismatch is corruption, not a race to retry. It has to be strong for
    // that to hold -- a spurious weak failure would panic a healthy mutex --
    // and release-ordered for the same reason try_release() is.
    auto const publish = [&](State new_mutex_state) {
        if (!m_state.compare_exchange_strong(old_mutex_state, new_mutex_state,
                                             std::memory_order_release, std::memory_order_relaxed))
            [[unlikely]] {
            panic("Mutex handoff state changed");
        }
    };

    // Interrupts off because the queue's lock is a spin lock the timeout
    // handler can take from interrupt context. Preemption off from the
    // publish to the wake: between the two the mutex is owned by a thread
    // that is not running yet, and were this thread preempted there, every
    // other contender would queue behind a sleeping owner for as long as the
    // preemption lasted. It also keeps the woken thread, and the one this
    // thread's lost weight may now let ahead of it, from preempting it while
    // it holds the locks.
    arch::AutoInterruptDisabler const irq_off;
    task::AutoPreemptDisabler const preempt_off;
    auto const token = concurrent::ChainLockTokenGenerator::next();
    auto &queue_lock = m_waiters.get_lock().lock();
    while (true) {
        queue_lock.acquire_first_in_chain(token);
        auto threads =
            m_waiters.lock_for_wake_operation_locked<Thread::UnparkList>(1, default_hook);
        if (!threads) {
            queue_lock.release();
            give_way();
            continue;
        }

        // The owner pointer *is* the state, and Contended goes with it only
        // while somebody is still queued -- it is what tells the new owner's
        // release there is a queue to consult. Handing off to the last waiter
        // leaves it clear, so that release takes the fast path like any other
        // uncontended one. The thread to wake is still in the queue until the
        // wake, so it is counted there.
        if (!threads->empty()) {
            auto *const new_owner = &*threads->front();
            auto new_mutex_state = static_cast<State>(reinterpret_cast<usize>(new_owner));
            if (m_waiters.size() > 1) {
                new_mutex_state |= State::Contended;
            }
            publish(new_mutex_state);
        } else {
            publish(State::Available);
        }

        // Known only from the wake, which picks the CPU. A contender on that CPU would otherwise
        // spin, preemption off, in the way of the owner it waits for; and the releaser itself may
        // be that contender, before the new owner has run at all.
        auto const woken_onto = m_waiters.wake_threads_locked(
            ustl::move(*threads), default_hook, task::OwnedWaitQueue::WakeOption::AssignOwner);
        record_handed_over_cpu(woken_onto);
        queue_lock.release();
        return;
    }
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
