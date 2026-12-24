/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef OURS_DPC_HPP
#define OURS_DPC_HPP 1

#include <ours/compiler.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/status.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/types.hpp>
#include <ours/types.hpp>

#include <atomic>

#include <lockdep/lock_class.hpp>
#include <ustl/collections/intrusive/list.hpp>

namespace ours {
/// The tier a `Dpc` is submitted at. `DpcRunner` runs one worker per tier per CPU, each running a
/// callback to completion before its next, so a higher tier only starts ahead of lower-tier work
/// still waiting.
enum class DpcPriority {
    Low,
    Normal,
    High,
    Count,
};

/// A deferred callback, run later on the enqueuing CPU's `DpcRunner` worker thread, for interrupt
/// or scheduler context where the work must not run inline or must not block. A bare descriptor,
/// linked and unlinked by reference: the owner keeps it alive and at a fixed address while
/// `state()` is anything other than `Idle`.
class Dpc final: public ustl::collections::intrusive::ListBaseHook<> {
    using Self = Dpc;

  public:
    /// A plain function pointer, handed the `Dpc` itself; the callback's context travels in
    /// `arg()`. Not a `std::function`: a `Dpc` is submitted where nothing may allocate, and this
    /// kernel has no global `operator new`.
    using Func = auto (*)(Self *) -> void;

    enum class State {
        /// Not queued anywhere; safe to destroy, move out of, or
        /// re-enqueue.
        Idle,

        /// Linked into some `DpcRunner` queue, not yet running.
        Queued,

        /// Popped off its queue and executing `Callback` right now.
        Running,
    };

    Dpc(Func func, void *arg = nullptr) : m_func(func), m_arg(arg) {
        DEBUG_ASSERT(m_func, "Dpc constructed without a callback");
    }

    /// The context handed to the constructor, typed at the use site so `Dpc` stays one type and
    /// `DpcRunner` keeps a single intrusive list.
    template <typename T>
    [[nodiscard]]
    auto arg() const -> T * {
        return static_cast<T *>(m_arg);
    }

    ~Dpc() {
        DEBUG_ASSERT(State::Idle == m_state, "Dpc destroyed while still queued or running");
    }

    Dpc(Self const &) = delete;
    auto operator=(Self const &) -> Self & = delete;

    [[nodiscard]]
    auto state() const -> State {
        return m_state;
    }

  private:
    friend class DpcRunner;

    State m_state{State::Idle};

    /// Where this `Dpc` is linked, valid while `m_state` is not `Idle`; lets `DpcRunner::cancel()`
    /// find the queue.
    CpuNum m_owner_cpu{};
    DpcPriority m_owner_priority{};

    Func m_func;
    void *m_arg;

    FORCE_INLINE
    auto invoke() -> void {
        m_func(this);
    }
};

/// Per-CPU home for `Dpc` worker threads: one `mm::CpuLocal` instance per CPU, one worker per
/// `DpcPriority` tier on each. `enqueue()` resolves through the calling CPU's instance, so a `Dpc`
/// runs on the CPU that submitted it.
class DpcRunner {
    using Self = DpcRunner;

  public:
    using Current = mm::CpuLocal::Current<DpcRunner>;
    using Level = DpcPriority;

    /// Builds |cpu|'s runner. Storage only -- no threads are spawned, so this
    /// is safe for a CPU that has not been started yet, and must run for every
    /// possible CPU before anything can enqueue.
    static auto init(CpuNum cpu) -> void;

    /// Starts |cpu|'s worker threads, one per `Level`. Separate from init() because a spawned
    /// thread pinned to a CPU cannot be placed until that CPU is online.
    static auto start_workers(CpuNum cpu) -> void;

    /// Stops |cpu|'s worker threads, as taking the CPU offline needs.
    ///
    /// Behavior: Each worker leaves at its next Dpc boundary, the Normal one before the others, and
    /// a Dpc not yet started stays queued, as does every one enqueued on |cpu| until
    /// start_workers(). The workers are not joined: an exit queues the Dpc that frees the thread on
    /// |cpu|'s Normal queue, so each is freed once that queue is served again.
    ///
    /// Returns:
    ///   - Ok: every worker is Dead, so none is queued on |cpu| again.
    ///   - TimeOut: one did not leave by |deadline|; a later call waits for the rest.
    ///   - BadState: a worker was stopped already, or |cpu| has none; the rest are still waited for.
    ///
    /// Pre:
    ///   - No start_workers() or stop_workers() for |cpu| runs at the same time.
    [[nodiscard]]
    static auto stop_workers(CpuNum cpu, time::Deadline deadline) -> Status;

    /// Moves every Dpc queued on |cpu|, whose workers are stopped, onto the calling CPU's queue of
    /// the same level, since |cpu| is going offline. Each Dpc's owner becomes this CPU, so cancel()
    /// finds it here; a Dpc a thread queued as it exited on |cpu| may run here. The caller
    /// serialises this with start_workers() for |cpu|.
    static auto take_over_from(CpuNum cpu) -> void;

    /// Queues `dpc` on the calling CPU's `level` worker.
    ///
    /// `dpc` must be `Idle` on entry and must stay alive and at a fixed
    /// address until `state()` reports `Idle` again -- i.e. until it has
    /// either run or been `cancel()`ed.
    [[nodiscard]]
    static auto enqueue(Dpc &dpc, Level level) -> Status;

    /// Removes `dpc` before it runs, if still possible.
    ///
    /// Returns `Ok` if it was queued and has now been unlinked,
    /// `NotFound` if it was already `Idle` (nothing to cancel), or
    /// `BadState` if it is `Running` right now -- the caller must
    /// synchronize with completion some other way in that case.
    ///
    /// The caller must not race this against a concurrent `enqueue()`
    /// of the same `dpc`; like `enqueue()` itself, pairing these calls
    /// correctly for one `Dpc` is the caller's responsibility, not
    /// something the queue locks arbitrate.
    [[nodiscard]]
    static auto cancel(Dpc &dpc) -> Status;

  private:
    /// The only code outside `Dpc` itself allowed to touch its bookkeeping fields; the nested
    /// `Queue` reaches them through the shared enclosing scope.
    static auto mark_queued(Dpc &dpc, CpuNum cpu, Level level) -> void {
        dpc.m_state = Dpc::State::Queued;
        dpc.m_owner_cpu = cpu;
        dpc.m_owner_priority = level;
    }

    static auto mark_running(Dpc &dpc) -> void {
        dpc.m_state = Dpc::State::Running;
    }

    static auto mark_idle(Dpc &dpc) -> void {
        dpc.m_state = Dpc::State::Idle;
    }

    [[nodiscard]]
    static auto state_of(Dpc const &dpc) -> Dpc::State {
        return dpc.m_state;
    }

    [[nodiscard]]
    static auto owner_cpu_of(Dpc const &dpc) -> CpuNum {
        return dpc.m_owner_cpu;
    }

    [[nodiscard]]
    static auto owner_level_of(Dpc const &dpc) -> Level {
        return dpc.m_owner_priority;
    }

    /// One priority tier's worker: its own thread and queue. Self-contained: `start()` spawns and
    /// pins the thread.
    class Queue {
      public:
        /// Spawns the worker thread for this queue, pinned to `cpu`. The
        /// queue must have no worker: none started yet, or stop() done.
        [[nodiscard]]
        auto start(char const *name, CpuNum cpu) -> Status;

        /// Tells the worker to leave its loop and waits until it has; see
        /// DpcRunner::stop_workers().
        [[nodiscard]]
        auto stop(time::Deadline deadline) -> Status;

        /// Moves every Dpc on |from| to the end of this queue, owned by
        /// |cpu| at |level|, and wakes this queue's worker if any moved.
        auto take_over(Queue &from, CpuNum cpu, Level level) -> void;

        auto enqueue(Dpc &dpc, CpuNum cpu, Level level) -> void;

        [[nodiscard]]
        auto cancel(Dpc &dpc) -> Status;

      private:
        auto do_work() -> i32;

        sync::Event m_event;

        /// Signalled by the worker as it leaves its loop, the last thing it
        /// does to this queue. Unsignalled by start().
        sync::Event m_stopped;

        lockdep::Lock<sync::SpinLock> m_lock{lockdep::lock_class<struct DpcQueueLock>()};

        /// The worker, or null when the queue has none. Written by start()
        /// and stop(), which their callers serialise.
        task::Thread *m_thread{};

        /// stop() has asked the worker to leave. Read by the worker in the
        /// same critical section that pops a Dpc, so a Dpc is either popped
        /// and run by this worker or left for the next one.
        bool m_stopping TA_GUARDED(m_lock) = false;

        ustl::collections::intrusive::List<Dpc> m_list TA_GUARDED(m_lock);
    };

    Queue m_dpc_queues[static_cast<usize>(Level::Count)];
};

} // namespace ours

#endif // #ifndef OURS_DPC_HPP
