/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_WAIT_QUEUE_HPP
#define OURS_TASK_WAIT_QUEUE_HPP 1

#include <ours/status.hpp>
#include <ours/sync/chain_lock.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/sync/types.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/types.hpp>
#include <ours/time/timer.hpp>
#include <ours/types.hpp>

#include <gktl/canary.hpp>
#include <lockdep/lock_class.hpp>
#include <ustl/collections/intrusive/set.hpp>
#include <ustl/collections/intrusive/set_hook.hpp>
#include <ustl/function/function_ref.hpp>
#include <ustl/option.hpp>

namespace ours::task {
// Every byte a thread is made of has a name: a gap is a padding member, sized to be renamed into
// the next field that needs the room.
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wpadded"

class WaiterState {
    using Self = WaiterState;

  public:
    /// Which wait path currently owns this waiter state, written under the thread's PI lock.
    enum class WaitKind : u8 {
        Idle = 0,
        Sleeping,
        QueuedPlain,
        QueuedOwned,
    };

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

    /// Opaque caller tag recorded on the last park (e.g. RwLock reader/writer classification).
    [[nodiscard]]
    FORCE_INLINE
    auto tag() const -> u8 {
        return m_tag;
    }

    /// Which wait path currently holds this thread.
    ///
    /// Pre:
    ///   - The caller holds the thread's PI lock.
    [[nodiscard]]
    FORCE_INLINE
    auto wait_kind() const -> WaitKind {
        return m_kind;
    }

    /// Whether the thread sleeps: it is parked on no queue, and its timeout or a signal wakes it.
    ///
    /// Pre:
    ///   - The caller holds the thread's PI lock.
    [[nodiscard]]
    FORCE_INLINE
    auto is_asleep() const -> bool {
        return m_kind == WaitKind::Sleeping;
    }

    /// Ends a timer-only sleep and unparks |thread|, returning the CPU it was placed on.
    ///
    /// Pre:
    ///   - The caller holds |thread|'s PI lock and wait_kind() == WaitKind::Sleeping.
    auto wake_from_sleep(Thread *thread, Status status) -> CpuNum;

    /// Ends a queue wait after dequeue and unparks |thread|, returning the CPU it was placed on.
    ///
    /// Pre:
    ///   - The caller holds |thread|'s PI lock and |thread| has been dequeued from its queue.
    auto wake_from_queue(Thread *thread, Status status) -> CpuNum;

    /// Ends the wait of a thread about to be made ready: no signal can interrupt it any more.
    ///
    /// Pre:
    ///   - The caller holds the thread's PI lock.
    auto end_wait(Thread *) -> void;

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
        /// Higher-ranked disciplines wake ahead of lower-ranked ones; equal disciplines order by
        /// `finish`, falling back to arrival order so interchangeable waiters are served FIFO.
        FORCE_INLINE
        auto operator<(QueueKey const &other) const noexcept -> bool {
            if (discipline != other.discipline) {
                return outranks(discipline, other.discipline);
            }
            if (finish != other.finish) {
                return finish < other.finish;
            }
            return seq < other.seq;
        }

        SchedTime finish{};
        u64 seq = 0;
        Discipline discipline{Discipline::Normal};
        u32 padding0{};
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
        return m_pi_profile.inherited_weight;
    }

  private:
    friend class Scheduler;
    friend class WaitQueueBase;
    friend class OwnedWaitQueue;

    gktl::Canary m_canary;
    /// See wait_kind().
    WaitKind m_kind = WaitKind::Idle;
    bool m_has_pi_edge = false;
    u8 m_tag = 0;
    [[maybe_unused]]
    u8 m_padding0{};
    WaitQueueBase *m_waitqueue = nullptr;
    InheritedProfile m_pi_profile{};
    Status m_blocked_status;
    Interruptible m_interruptible;
    /// When the thread parked, which a change of its weight re-keys it from.
    SchedTime m_arrived;
    /// Beside the hook: a walk of the queue's tree reads these two of each waiter it passes.
    QueueKey m_queue_key;
    ustl::collections::intrusive::SetMemberHook<> m_managed_hook;

  public:
    USTL_DECLARE_HOOK_OPTION(Self, m_managed_hook, ManagedOption);
};

/// noexcept is load-bearing: the intrusive tree static_asserts that its
/// comparator cannot throw.
using WaiterOrder = decltype([](WaiterState const &lhs, WaiterState const &rhs) noexcept {
    return lhs.queue_key() < rhs.queue_key();
});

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

    /// TA_RETURN_CAPABILITY lets `TA_REQUIRES(get_lock())` on a method be satisfied by a
    /// `Guard guard{m_lock, IrqSave}` in its caller: the analysis matches
    /// capabilities by expression.
    TA_RETURN_CAPABILITY(m_lock) FORCE_INLINE auto get_lock() -> lockdep::Lock<sync::ChainLock> & {
        return m_lock;
    }

    /// The thread that inherits the weight of this queue's waiters.
    ///
    /// Returns:
    ///   - the thread an OwnedWaitQueue was given to.
    ///   - null: it has no owner, or is a plain WaitQueue, which never has one. A priority
    ///     inheritance chain ends here.
    TA_REQUIRES(get_lock())
    auto owner() -> Thread *;

  protected:
    enum class Type : u32 {
        Plain,
        Owned,
    };

    ~WaitQueueBase() = default;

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
                                     WaiterState::Place const *place = nullptr, u8 tag = 0)
        -> Status;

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
    ///   - it holds no chain lock and is in no transaction.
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
    lockdep::Lock<sync::ChainLock> m_lock{lockdep::lock_class<struct WaitQueueLock>};
    /// Hands out QueueKey::seq. Per-queue rather than global: it only has
    /// to order waiters against their own queue's peers.
    u64 m_next_seq;
};
#pragma clang diagnostic pop

/// What a park looks at before it parks, under the queue's lock: the status the wait ends with
/// when there is nothing to wait for, or nothing.
using ParkCheck = ustl::function::FunctionRef<auto()->ustl::Option<Status>>;

/// What a notify does under the queue's lock before it takes the waiters off, or nothing.
using NotifyStep = ustl::function::FunctionRef<auto()->void>;

class WaitQueue final: public WaitQueueBase {
  public:
    WaitQueue() : WaitQueueBase(Type::Plain) {}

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
                     ParkCheck check = {}) -> Status;

    /// Asserts that a thread may be woken here: a caller that holds a spin lock holds preemption
    /// off too.
    ///
    /// Behavior: for code that wakes a thread only on some calls, so that every call checks its
    /// caller, and not the rare one alone that finds somebody waiting.
    static auto assert_may_notify() -> void;

    /// Wakes the waiter the scheduler would run first, if there is one, with |status|.
    ///
    /// Behavior: as notify_all_with(), for one waiter.
    auto notify_one_with(Status status, NotifyStep step) -> void;

    /// Wakes every waiter, each with |status|.
    ///
    /// Behavior: |step| runs first, under the queue's lock, which the waiters are taken off under
    /// too: what it reads or writes changes together with who waits. All of them are made ready
    /// before any of them can run on this CPU, and a CPU that has to reschedule is asked once. One
    /// that outranks the caller runs before this returns, unless the caller holds preemption off or
    /// is in an interrupt handler. The queue is not touched once the first waiter is made ready, so
    /// its owner may be one of them and free it.
    ///
    /// Pre:
    ///   - |step| does not block or wake a thread.
    ///   - A caller that holds a spin lock holds preemption off too, or it would be switched away
    ///     from with the lock.
    auto notify_all_with(Status status, NotifyStep step) -> void;

    auto notify_one(Status const status) -> void {
        notify_one_with(status, {});
    }

    auto notify_all(Status const status) -> void {
        notify_all_with(status, {});
    }

  private:
    auto notify_up_to(usize max_wake, Status status, NotifyStep step) -> void;
};

} // namespace ours::task

#endif // #ifndef OURS_TASK_WAIT_QUEUE_HPP
