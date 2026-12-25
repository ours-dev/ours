/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_WAIT_QUEUE_BASE_HPP
#define OURS_TASK_WAIT_QUEUE_BASE_HPP 1

#include <ours/status.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/sync/types.hpp>
#include <ours/task/scheduler_types.hpp>
#include <ours/task/types.hpp>
#include <ours/time/timer.hpp>
#include <ours/types.hpp>

#include <gktl/canary.hpp>
#include <lockdep/lock_class.hpp>
#include <ustl/collections/intrusive/set.hpp>
#include <ustl/collections/intrusive/set_hook.hpp>
#include <ustl/function/function.hpp>
#include <ustl/option.hpp>

namespace ours::task {
/// Whether a waiter waits for what it waits for alone, or to share it with others that do.
enum class WaitMode : u8 {
    Exclusive,
    Shared,
};

class WaiterState {
    using Self = WaiterState;

  public:
    /// Where a waiter stood in its queue: what orders it among the others, less its weight.
    struct Place {
        SchedTime arrived;
        u64 seq;
    };

    /// The place of the last park. A thread woken from a queue that parks in it again, to wait for
    /// the same thing, gives this back and stands where it stood.
    [[nodiscard]]
    FORCE_INLINE
    auto place() const -> Place {
        return Place{m_arrived, m_queue_key.seq};
    }

    /// Writes what a sleep is woken by.
    ///
    /// Pre:
    ///   - the caller holds the thread's PI lock. It lets it go, and then parks
    ///     (Scheduler::park_thread()).
    auto prepare_sleep(Thread *, Interruptible, Status) -> void;

    /// The mode of the last park in an owned queue, for whoever chooses whom to wake under that
    /// queue's lock.
    [[nodiscard]]
    FORCE_INLINE
    auto wait_mode() const -> WaitMode {
        return m_wait_mode;
    }

    /// Answers the CPU the thread was put on (Scheduler::unpark_thread()).
    auto unsleep(Thread *, Status status) -> CpuNum;

    auto wait_queue() -> WaitQueueBase * {
        return m_waitqueue;
    }

    [[nodiscard]]
    auto is_interruptible() const -> bool {
        return m_interruptible == Interruptible::Yes;
    }

    FORCE_INLINE
    auto status() const -> Status {
        return m_blocked_status;
    }

    /// The order a waiter takes its turn in, smallest first: the time it parked plus a virtual
    /// period at its weight (`finish_of()`), in the one unit every discipline shares. A waiter
    /// that parked earlier is first, and a heavier one is moved earlier by the difference of its
    /// period from a lighter one's, which is bounded, so a heavy waiter that parks long after
    /// another does not pass it. Waiters of one weight are served in arrival order.
    ///
    /// The key is stored, not read off the thread each time it is compared: the tree is walked
    /// under the queue's lock, and a thread's scheduling context is guarded by its own PI lock,
    /// which must never be taken underneath a wait queue's spin lock. A waiter whose weight changes
    /// while it is parked is re-keyed explicitly, by WaitQueueBase::requeue_waiter_locked(), from
    /// the time it parked and its new weight.
    struct QueueKey {
        /// Equal keys fall back to arrival order, so interchangeable waiters are served FIFO.
        FORCE_INLINE
        auto operator<(QueueKey const &other) const noexcept -> bool {
            if (finish != other.finish) {
                return finish < other.finish;
            }
            return seq < other.seq;
        }

        SchedTime finish;
        u64 seq;
    };

    [[nodiscard]]
    FORCE_INLINE
    auto queue_key() const noexcept -> QueueKey const & {
        return m_queue_key;
    }

    /// What this waiter has added to the inherited weight of the owned queue it waits in: its
    /// effective weight when it was added, plus every change of it a propagation carried to the
    /// queue. Zero when it has added nothing, which is every waiter until the park path adds its
    /// edge. It is the waiter's own record, not read off its effective weight when the edge is
    /// removed, because the queue is owed back exactly what it was given. Written under the
    /// waiter's PI lock and the queue's lock, which every edge change holds.
    [[nodiscard]]
    FORCE_INLINE
    auto pi_contribution() const noexcept -> Weight {
        return m_pi_contribution;
    }

  private:
    friend class WaitQueueBase;
    friend class OwnedWaitQueue;

    gktl::Canary m_canary;
    WaitQueueBase *m_waitqueue;
    Status m_blocked_status;
    Interruptible m_interruptible;
    QueueKey m_queue_key;
    /// When the thread parked, which a change of its weight re-keys it from.
    SchedTime m_arrived;
    Weight m_pi_contribution{};
    WaitMode m_wait_mode = WaitMode::Exclusive;
    ustl::collections::intrusive::SetMemberHook<> m_managed_hook;

  public:
    USTL_DECLARE_HOOK_OPTION(Self, m_managed_hook, ManagedOption);
};

/// noexcept is load-bearing: the intrusive tree static_asserts that its
/// comparator cannot throw.
using WaiterOrder = decltype([](WaiterState const &lhs, WaiterState const &rhs) noexcept {
    return lhs.queue_key() < rhs.queue_key();
});

/// What a park looks at before it parks, under the queue's lock: the status the wait ends with
/// when there is nothing to wait for, or nothing.
using ParkCheck = ustl::function::Function<auto()->ustl::Option<Status>>;

/// Shared wait queue storage and operations for both concrete queue types.
class WaitQueueBase {
    using Self = WaitQueueBase;

  public:
    /// Wakes |thread| out of this queue, if it is still waiting in it. The caller holds |thread|'s
    /// PI lock and keeps it: the wake is aimed at one thread because the caller has just looked at
    /// it under that lock and decided (suspend_or_kill() saw it Parked and interruptible,
    /// handle_timeout() won the lock against the thread's own timer cancel).
    ///
    /// The queue's lock, and for an owned queue the chain after it, is taken as a walk from the
    /// thread under the token |thread|'s lock is held under, and **false means an older walk held a
    /// lock on the way**: nothing was done, and the caller must let go of |thread|'s PI lock and
    /// begin again from reading what the thread is doing. A caller waits only for a younger holder,
    /// which gives way, since a walk along the priority inheritance chain may hold the queue and
    /// wait for the thread. The thread's edge into an owned queue is taken back under that chain,
    /// before the queue's lock goes.
    ///
    /// True when the thread was woken, and equally when it was no longer in this queue: a notify or
    /// a timeout got there first, and that wake is theirs.
    [[nodiscard]]
    auto try_unpark_thread(Thread *thread, Status = Status::Ok) -> bool;

    /// How many times try_unpark_thread() has found a lock on the way held by an older walk and
    /// gone back to its caller, over all queues since boot: what a hot queue costs a timeout or a
    /// kill, and the evidence that the wake gave way and did not wait.
    static auto unpark_give_ways() -> u64;

    /// Puts |thread|, which waits in this queue, back at the place its weight now gives it: out of
    /// the tree, a new key from the time it parked and its effective weight, and in again. The
    /// arrival number is kept, so a waiter re-keyed by priority inheritance does not lose the
    /// tiebreak it earned by getting here first. The caller holds the queue's lock and |thread|'s
    /// PI lock, and has already worked out its effective profile.
    TA_REQUIRES(get_lock())
    auto requeue_waiter_locked(Thread *thread) -> void;

    FORCE_INLINE
    auto size() const -> usize {
        return m_waiters.size();
    }

    FORCE_INLINE
    auto is_empty() const -> bool {
        return m_waiters.empty();
    }

    FORCE_INLINE
    auto peek() -> Thread * {
        return nullptr;
    }

    /// TA_RETURN_CAPABILITY lets `TA_REQUIRES(get_lock())` on a method be satisfied by a
    /// `Guard<sync::ChainSpinLock, IrqSave> guard{m_lock}` in its caller: the analysis matches
    /// capabilities by expression.
    TA_RETURN_CAPABILITY(m_lock)
    FORCE_INLINE auto get_lock() -> lockdep::Lock<sync::ChainSpinLock> & {
        return m_lock;
    }

  protected:
    enum class Type : u32 {
        Plain,
        Owned,
    };

    ~WaitQueueBase() = default;

    /// Parks the current thread until a wake or the deadline, unless |check| finds nothing to wait
    /// for.
    ///
    /// Behavior: one transaction, which takes the thread's PI lock and then this queue's. |check|
    /// is called once, under both, and the thread is enqueued under the same hold, so a notify
    /// that follows what |check| saw finds the thread queued. An empty |check| parks.
    ///
    /// Returns:
    ///   - what |check| answered, without parking.
    ///   - TimeOut, or the signal's status, when one of them stops the park before it starts.
    ///   - otherwise the status the thread was woken with.
    ///
    /// Pre:
    ///   - the thread holds no chain lock.
    ///   - |check| takes no chain lock and does not block: it runs in the finalized transaction,
    ///     with interrupts and preemption off.
    auto park_thread(Thread *, time::Deadline = time::Deadline::infinite(),
                     ThreadSignals = ThreadSignals::None, Interruptible = Interruptible::Yes,
                     ParkCheck const &check = {}) -> Status;

    /// Waits for what |attempt| queues the current thread for, holding nothing while it waits.
    ///
    /// Behavior: |attempt| returns a Transaction::Result<ustl::Option<Status>> and runs as in
    /// Transaction::until_done(). It answers a status to end the wait without parking, or nothing
    /// once it has queued the thread, and lets go of its locks as it returns.
    ///
    /// Returns:
    ///   - what |attempt| answered, without parking.
    ///   - otherwise the status the thread was woken with.
    ///
    /// Pre:
    ///   - |curr| is the caller, in no transaction.
    ///   - an attempt that answers nothing has left |curr| Parked and queued
    ///     (park_thread_preamble_locked()).
    ///
    /// Post:
    ///   - the caller holds no chain lock: what one guards is to be read again under it.
    template <typename Attempt>
    static auto park(Thread *curr, time::Deadline deadline, Attempt &&attempt) -> Status {
        using Transaction = kconcurrent::ChainLockTransaction;
        // Kept until the thread runs again: a wake raised on this CPU between the attempt's unlock
        // and the switch would wait for a switch that cannot happen until its handler returns.
        Transaction::StateSaver<lockdep::IrqSaveAndPreemptDisable> saver;
        if (auto const answer = Transaction::until_done_under(saver, attempt); answer.is_some()) {
            return *answer;
        }
        return park_queued(curr, deadline);
    }

    /// Queues the thread: what a park() attempt does under its locks. The caller's transaction
    /// holds the thread's PI lock and this queue's. A notify after those go finds the waiter
    /// queued, and its wake waits for the waiter to be off its CPU.
    ///
    /// |place| puts the waiter where an earlier park in this queue had it, not at the back.
    TA_REQUIRES(get_lock())
    auto park_thread_preamble_locked(Thread *, time::Deadline, ThreadSignals, Interruptible,
                                     WaiterState::Place const *place = nullptr) -> Status;

    /// Parks a queued thread that keeps its PI lock, in the caller's transaction. Only tests do
    /// that, of the transaction that crosses a switch with it.
    auto park_thread_postamble(Thread *, time::Deadline) -> Status;

    /// Removes the head waiter and returns its thread; notify_one/notify_all and the two-phase
    /// lock_for_notify_* pair differ only in what they do after this.
    TA_REQUIRES(get_lock())
    auto dequeue_front_locked(Status status) -> Thread *;

    /// Second half of a plain queue's wake: resumes the thread. Called with the queue lock dropped,
    /// since it takes |thread|'s PI lock itself (the outer lock), and only for a thread this queue
    /// dequeued. An owned queue wakes through OwnedWaitQueue::wake_threads_locked() instead, which
    /// takes the edge back under the chain first.
    auto wake_dequeued_thread(Thread *thread, Status status) -> void;

    auto verify_type(Type type) const -> void;

    static auto as_owned(Self *queue) -> OwnedWaitQueue *;

  private:
    friend class WaitQueue;
    friend class OwnedWaitQueue;
    friend struct WaitQueueTestAccess;

    explicit WaitQueueBase(Type type);

    /// The part of a park after its thread is queued: arms the deadline, leaves the CPU, and says
    /// what woke it.
    ///
    /// Pre:
    ///   - |curr| is the caller, Parked, with interrupts and preemption off.
    ///   - it holds its PI lock and no other chain lock, or no chain lock and no transaction.
    static auto park_queued(Thread *curr, time::Deadline deadline) -> Status;

    /// Puts |waiter| in the queue. The caller holds |waiter|'s thread PI lock too.
    TA_REQUIRES(get_lock())
    auto enqueue_waiter_locked(WaiterState &waiter, WaiterState::Place const *place = nullptr)
        -> void;

    /// Takes |waiter| off this queue and records |status| as what it was woken with. Returns false
    /// if the waiter was already off this queue, the normal outcome when a timeout and a notify
    /// race for it.
    TA_REQUIRES(get_lock())
    auto dequeue_waiter_locked(WaiterState &waiter, Status status) -> bool;

    /// wake_dequeued_thread() for a caller that already holds |thread|'s PI lock
    /// (try_unpark_thread()); a lock taken alone does not nest, so that caller must not go through
    /// the form that takes it. The hold has to give what wake_dequeued_thread()'s own does,
    /// interrupts and preemption off: suspend_or_kill() takes it IrqSaveAndPreemptDisable, and
    /// handle_timeout() runs in the timer interrupt.
    auto wake_dequeued_thread_locked(Thread *thread, Status status) -> void;

    /// Handler for time counted tasks.
    static auto handle_timeout(time::Timer *timer, Thread *thread) -> void;

    /// The canary checks the base storage. The immutable tag identifies the
    /// concrete queue for owner-specific operations.
    gktl::Canary m_canary;
    Type const m_type;
    USTL_DECLARE_MULTISET(WaiterState, Queue, ustl::collections::intrusive::Compare<WaiterOrder>,
                          WaiterState::ManagedOption);
    Queue m_waiters;
    /// Held with interrupts off, always: a timeout firing on this CPU takes it from its timer
    /// callback (handle_timeout(), through try_unpark_thread()) and would spin for ever on a holder
    /// it had interrupted.
    lockdep::Lock<sync::ChainSpinLock> m_lock{lockdep::lock_class<struct WaitQueueLock>()};
    /// Hands out QueueKey::seq. Per-queue rather than global: it only has
    /// to order waiters against their own queue's peers.
    u64 m_next_seq;
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_WAIT_QUEUE_BASE_HPP
