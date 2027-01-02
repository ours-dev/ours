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
class DpcQueue;

/// The tier a `Dpc` is submitted at. `DpcRunner` runs one worker per tier per CPU, each running a
/// callback to completion before its next, so a higher tier only starts ahead of lower-tier work
/// still waiting.
enum class DpcPriority {
    Low,
    Normal,
    High,
    Count,
};

// No gap is left to the compiler: each is a padding member, sized to be renamed into the next field
// that needs the room.
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wpadded"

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

    enum class State : u8 {
        /// Not queued, and its callback not running: safe to destroy or to enqueue again.
        Idle,

        /// Linked into some queue, not yet running.
        Queued,

        /// Popped off its queue, its callback running.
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
        DEBUG_ASSERT(State::Idle == state(), "Dpc destroyed while still queued or running");
    }

    Dpc(Self const &) = delete;
    auto operator=(Self const &) -> Self & = delete;

    /// Where the Dpc is between two runs.
    ///
    /// Behavior: takes no lock, so any answer but Idle may be old by the time it is read. Idle
    /// stands until the next enqueue(), and everything the callback did is visible to who reads it.
    [[nodiscard]]
    auto state() const -> State {
        return m_state.load(std::memory_order_acquire);
    }

  private:
    friend DpcQueue;

    /// Written under the lock of the queue m_queue names. Setting Idle is the queue's last touch of
    /// the Dpc, which its owner may free as soon as it reads that.
    std::atomic<State> m_state{State::Idle};
    [[maybe_unused]]
    u8 m_padding0{};
    [[maybe_unused]]
    u16 m_padding1{};
    [[maybe_unused]]
    u32 m_padding2{};

    /// The queue it is on while Queued or Running, null while Idle. While non-null it changes only
    /// under the current queue's lock (to another queue in take_over(), or to null on cancel /
    /// completion / release), so DpcQueue::with_queue_of() can lock and re-verify it without racing
    /// a subsequent enqueue() onto a different queue.
    std::atomic<DpcQueue *> m_queue{nullptr};

    Func m_func;
    void *m_arg;
};
#pragma clang diagnostic pop

/// One tier of one CPU: a queue of Dpcs and the worker thread that runs them.
class DpcQueue {
    using Self = DpcQueue;

  public:
    /// Who waits in cancel_sync(), on its own stack.
    class Canceller;

    DpcQueue() = default;
    DpcQueue(DpcQueue const &) = delete ("its Dpcs point to it");
    auto operator=(DpcQueue const &) -> DpcQueue & = delete ("its Dpcs point to it");

    /// Makes sure that start() has a thread to start.
    ///
    /// Returns:
    /// - Ok: it has
    /// - NoResource: there is no memory for one
    [[nodiscard]]
    auto prepare(char const *name) -> Status;

    /// Starts the prepared thread as the worker, pinned to |cpu|.
    ///
    /// Pre:
    /// - prepare() answered Ok since the last start(), and the queue has no worker
    /// - |cpu| is online
    auto start(CpuNum cpu) -> void;

    [[nodiscard]]
    auto has_worker() const -> bool {
        return m_thread != nullptr;
    }

    /// Asks the worker to leave before its next Dpc; join() or keep_serving() follows.
    auto ask_to_stop() -> void;

    /// Waits until the worker asked to stop is gone.
    ///
    /// Returns:
    /// - Ok: the queue has no worker, and a Dpc on it waits for the next
    /// - TimeOut: it was still in a Dpc at |deadline|
    [[nodiscard]]
    auto join(time::Deadline deadline) -> Status;

    /// Undoes ask_to_stop() and join(): the queue is served again on |cpu|.
    ///
    /// Behavior: a worker that has not read the request stays. One that has is waited for, with
    /// only its exit before it, and the prepared thread takes its place.
    ///
    /// Pre:
    /// - prepare() answered Ok since the last start()
    auto keep_serving(CpuNum cpu) -> void;

    /// Moves every Dpc on |from|, which has no worker, to the end of this queue.
    auto take_over(DpcQueue &from) -> void;

    auto enqueue(Dpc &dpc) -> void;

    /// The queue's half of DpcRunner::cancel() and cancel_sync().
    ///
    /// Behavior: a |canceller| that is not null is registered if the callback is running.
    ///
    /// Returns:
    /// - Ok: |dpc| was queued and is Idle
    /// - NotFound: it was Idle
    /// - BadState: its callback is running, and |canceller| is told when that has ended
    [[nodiscard]]
    static auto cancel(Dpc &dpc, Canceller *canceller) -> Status;

    /// DpcRunner::release().
    static auto release(Dpc &dpc) -> void;

  private:
    /// What the worker is doing about its queue.
    enum class Worker : u8 {
        /// Takes the next Dpc.
        Serving,
        /// Asked to leave, and has not read that yet: it can still be told to stay.
        Stopping,
        /// Has read it, and does nothing but exit.
        Left,
    };

    /// Runs |operation| on the queue |dpc| is on or was last on, with its lock held.
    template <typename Operation>
    static auto with_queue_of(Dpc &dpc, Operation &&operation) -> Status;

    auto run() -> i32;

    /// Waits for a Dpc and makes it the running one, or answers null once asked to stop.
    [[nodiscard]]
    auto next() -> Dpc *;

    /// The running Dpc is done with: Idle, and its cancellers told.
    TA_REQUIRES(m_lock)
    auto finish_running() -> void;

    sync::Event m_event;

    lockdep::Lock<sync::SpinLock> m_lock{lockdep::lock_class<struct DpcQueueLock>};

    ustl::collections::intrusive::List<Dpc> m_list TA_GUARDED(m_lock);

    /// The Dpc whose callback the worker is in. Null again once the callback has returned or
    /// released it, after which the worker does not touch it.
    Dpc *m_running TA_GUARDED(m_lock) = nullptr;

    /// Those who wait for m_running, and for nothing else: a callback may want a lock that a
    /// canceller of an earlier Dpc holds.
    ustl::collections::intrusive::List<Canceller> m_cancellers TA_GUARDED(m_lock);

    Worker m_worker TA_GUARDED(m_lock) = Worker::Serving;

    /// The worker, null when there is none, and the thread start() starts next, made before the
    /// worker is stopped so that starting again cannot fail. Both belong to whoever starts and
    /// stops the CPU's workers, one at a time.
    task::Thread *m_thread = nullptr;
    task::Thread *m_spare = nullptr;
};

/// Per-CPU home for `Dpc` worker threads: one `mm::CpuLocal` instance per CPU, one worker per
/// `DpcPriority` tier on each. `enqueue()` resolves through the calling CPU's instance, so a `Dpc`
/// runs on the CPU that submitted it.
class DpcRunner {
    using Self = DpcRunner;

  public:
    using Level = DpcPriority;

    /// Every possible CPU's, from CpuLocal::init() on: a Dpc may be enqueued on a CPU long before
    /// that CPU has a worker to run it.
    static mm::CpuLocal::Object<DpcRunner> PER_CPU;

    /// Makes sure that start_workers() has a thread for every `Level` of |cpu|, online or not.
    ///
    /// Returns:
    ///   - Ok: it has.
    ///   - NoResource: there is no memory for one.
    [[nodiscard]]
    static auto prepare_workers(CpuNum cpu) -> Status;

    /// Starts |cpu|'s worker threads, one per `Level`.
    ///
    /// Pre:
    ///   - |cpu| is online, and has no workers.
    ///   - prepare_workers() or stop_workers() for |cpu| answered Ok since they last started.
    static auto start_workers(CpuNum cpu) -> void;

    /// Stops |cpu|'s worker threads, as taking the CPU offline needs, or leaves all of them
    /// serving.
    ///
    /// Behavior: Each worker leaves at its next Dpc boundary, and a Dpc not yet started stays
    /// queued, as does every one enqueued on |cpu| until start_workers().
    ///
    /// Returns:
    ///   - Ok: the workers are gone, and start_workers() has the threads it needs.
    ///   - TimeOut: one was still in a Dpc at |deadline|; every level is served as before.
    ///   - NoResource: no memory to start them again later; nothing was stopped.
    ///   - BadState: |cpu| has no workers.
    ///
    /// Pre:
    ///   - No start_workers() or stop_workers() for |cpu| runs at the same time.
    [[nodiscard]]
    static auto stop_workers(CpuNum cpu, time::Deadline deadline) -> Status;

    /// Moves every Dpc queued on |cpu|, which is going offline, onto the calling CPU's queue of the
    /// same level.
    ///
    /// Behavior: cancel() finds each one where it is. A thread that exited on |cpu| may be freed
    /// here.
    ///
    /// Pre:
    ///   - |cpu|'s workers are stopped, and start_workers() for it does not run at the same time.
    static auto take_over_from(CpuNum cpu) -> void;

    /// Queues `dpc` on the calling CPU's `level` worker.
    ///
    /// `dpc` must be `Idle` on entry and must stay alive and at a fixed
    /// address until `state()` reports `Idle` again -- i.e. until it has
    /// either run or been `cancel()`ed.
    [[nodiscard]]
    static auto enqueue(Dpc &dpc, Level level) -> Status;

    /// Takes |dpc| off its queue, unless it is already running.
    ///
    /// Returns:
    ///   - Ok: it was queued, and will not run.
    ///   - NotFound: it was Idle.
    ///   - BadState: its callback is running, and may still use what it was given.
    ///
    /// Pre:
    ///   - Nobody enqueues |dpc| at the same time; take_over_from() may move it.
    [[nodiscard]]
    static auto cancel(Dpc &dpc) -> Status;

    /// Takes |dpc| off its queue, or waits until its callback has returned.
    ///
    /// Behavior: either way |dpc| is Idle and its callback not running, so both may be freed. A
    /// callback that called release() is not waited for.
    ///
    /// Returns:
    ///   - Ok: it was queued, and will not run.
    ///   - NotFound: it was Idle, or it ran to its end meanwhile.
    ///
    /// Pre:
    ///   - The caller may sleep, holds nothing the callback waits for, and is not the callback.
    ///   - Nobody enqueues |dpc| at the same time; take_over_from() may move it.
    static auto cancel_sync(Dpc &dpc) -> Status;

    /// Ends the run of |dpc| before its callback returns, from that callback.
    ///
    /// Behavior: from here on |dpc| is Idle: the callback may free it or enqueue it again, and
    /// neither the worker nor cancel_sync() waits for what is left of the callback.
    ///
    /// Pre:
    ///   - |dpc| is the one whose callback calls this, once.
    static auto release(Dpc &dpc) -> void;

  private:
    DpcQueue m_queues[static_cast<usize>(Level::Count)];
};

} // namespace ours

#endif // #ifndef OURS_DPC_HPP
