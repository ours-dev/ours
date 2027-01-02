/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_THREAD_HPP
#define OURS_TASK_THREAD_HPP 1

#if !__has_include(<ours/arch/thread.hpp>)
#error "The header <ours/arch/thread.hpp> is required by [protocol.module.task]"
#endif
#include <ours/arch/thread.hpp>
#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/dpc.hpp>
#include <ours/mm/alloc_state.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/mm/object_cache.hpp>
#include <ours/mm/stack.hpp>
#include <ours/mm/types.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/sync/chain_lock.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/config.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/preemption_state.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/types.hpp>
#include <ours/task/user_thread_callbacks.hpp>
#include <ours/task/wait_queue_base.hpp>

#include <gktl/canary.hpp>
#include <ktl/name.hpp>
#include <ktl/rwonce.hpp>
#include <lockdep/lock_class.hpp>
#include <lockdep/lock_context.hpp>
#include <sampler/stack_sample_request.hpp>
#include <ustl/collections/intrusive/list.hpp>
#include <ustl/function/bind.hpp>
#include <ustl/mem/container_of.hpp>
#include <ustl/util/enum_bits.hpp>
#include <ustl/util/noncopyable.hpp>

namespace logz4 {
class Domain;
} // namespace logz4

namespace ours {
namespace task {
    struct ExceptionContext;
    enum class ExceptionOutcome : u8;

    // Every byte a thread is made of has a name: a gap is a padding member, sized to be renamed into
    // the next field that needs the room.
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wpadded"

    class TaskState {
        using Self = TaskState;

      public:
        FORCE_INLINE
        auto init(ThreadStartRoutine entry, void *arg) -> void {
            m_entry_point = entry;
            m_arg = arg;
            m_retcode = 0;
        }

        /// Runs the entry point; joiners are woken through exited().
        FORCE_INLINE
        auto invoke() -> i32 {
            DEBUG_ASSERT(m_entry_point);
            m_retcode = m_entry_point(m_arg);
            return m_retcode;
        }

        FORCE_INLINE
        auto retcode() const -> i32 {
            return m_retcode;
        }

        FORCE_INLINE
        auto set_retcode(i32 retcode) -> void {
            m_retcode = retcode;
        }

        /// Signalled once, with Ok, by the switch away from a joinable thread for the last time.
        ///
        /// Behavior: until then the thread is running on its stack even if it is already Dead, so
        /// this, not the state, tells a joiner it may free the thread. Manual-reset: a join that
        /// comes after the signal returns at once. Not signalled by exit() itself, which holds the
        /// thread's PI lock, and nothing orders a joiner's inside it.
        FORCE_INLINE
        auto exited() -> sync::Event & {
            return m_exited;
        }

      private:
        i32 m_retcode;
        [[maybe_unused]]
        u32 m_padding0{};
        ThreadStartRoutine m_entry_point;
        void *m_arg;
        sync::Event m_exited;
    };

    class Thread {
        using Self = Thread;

      public:
        /// Where a thread is in its life, in the order it goes through it; Ready, Running, Parked
        /// and Suspended repeat.
        ///
        ///     Initial ---> Ready <--> Running ---> Dying ---> Dead
        ///        |           ^           |                     ^
        ///        |           +--- Parked / Suspended           |
        ///        +---------------------------------------------+  killed before it was started
        ///
        /// From Dying on it does not come back: no wait queue is given to it, and no signal reaches
        /// it.
        enum class State : u8 {
            /// Made, and never started: only resume() starts it.
            Initial,
            /// On a run queue.
            Ready,
            Running,
            /// Waits on a wait queue, or sleeps (WaiterState::is_asleep()).
            Parked,
            /// Stopped by suspend(), until resume() or kill().
            Suspended,
            /// Runs the last of its exit, which gives up what it owns.
            Dying,
            /// Ends at its next switch, or was never started.
            Dead,
        };

        friend auto to_string(Thread::State state) -> char const *;

        using Name = ktl::Name<32>;
        using TrampolineRoutine = auto (*)() -> void;
        using StartRoutine = ThreadStartRoutine;

        class Current;

        /// Creates a thread with `name` that will execute `entry` at `priority`. |arg| is handed to
        /// `entry`, and is the only context it gets; the return value of `entry` is passed to
        /// Current::exit(). A caller with a non-static member function or an extra argument wraps
        /// it in a captureless lambda, which converts to a plain function pointer and allocates
        /// nothing.
        ///
        /// This allocates a thread and places it in the global thread list; join() or detach()
        /// frees it, and one of them must be called. The thread is not scheduled until resume().
        static auto spawn(char const *, StartRoutine, void *arg, BaseProfile const &) -> Self *;

        static auto spawn(char const *, StartRoutine, void *arg, usize priority) -> Self *;

        /// |target_cpu| pins the new thread to one CPU instead of letting the scheduler choose;
        /// INVALID_CPU_NUM, the default, means "no opinion". It is for threads whose CPU is a
        /// property of what they are, the idlers, one per CPU: selection can only answer with an
        /// online CPU, and task::init() builds every idler while walking cpu_possible_mask(), long
        /// before the secondaries come up.
        static auto spawn_etc(KoId, char const *, StartRoutine, void *arg, BaseProfile const &,
                              TrampolineRoutine, Self *, CpuNum target_cpu = INVALID_CPU_NUM)
            -> Status;

        /// Builds a thread around the execution context that is already running: the boot-path
        /// counterpart of spawn_etc(), with no stack allocated and no entry point installed, since
        /// the caller is already on the stack the linker script provided (`Stack::init_first()`
        /// adopts it). spawn_etc() cannot run this early: Stack::init() needs the slab and
        /// VmAspace::kernel_aspace(), which come with init_pmm() and init_vmm().
        /// Scheduler::on_thread_init() is skipped likewise, as CpuLocal has installed only the
        /// running CPU's offset.
        static auto create_first(KoId, char const *, BaseProfile const &, Self *) -> void;

        /// Core method family.

        /// Waits until this thread has exited and left its stack, then reaps it: stores its return
        /// code in |retcode| when that is not null, takes it off SPAWNED_THREADS and destroys it.
        /// The caller must not be this thread.
        ///
        /// At most one thread may reap a given thread. The first join() claims it (Flags::Joined);
        /// a second join(), or a join() of a detached thread, answers BadState and touches nothing.
        /// The wait is not interruptible and ends at |deadline|: on TimeOut the claim is given back
        /// and the thread is left as it was. It waits on TaskState::exited(), signalled only once
        /// the thread has switched out for the last time, since a Dead thread is still running on
        /// its stack until its final reschedule (.agents/tasks/thread-join/DESIGN.md;
        /// `threadjoin.test` checks this contract).
        auto join(i32 *retcode, time::Deadline deadline) -> Status;

        /// Gives up the right to join this thread: it frees itself when it exits. A thread that has
        /// already exited is reaped here, through join(). A thread a join() has claimed answers
        /// BadState, since waking the joiner would race the thread freeing itself.
        auto detach() -> Status;

        /// Starts a thread that has not been started, and lets a suspended one go on.
        ///
        /// Behavior: a suspend() made before the start outlives it: the thread parks ahead of its
        /// entry, and the next resume() lets it go on. Otherwise a suspend it has not met yet is
        /// withdrawn. Nothing is done to a thread that is exiting or Dead.
        ///
        /// Returns:
        ///   - Ok: always.
        auto resume() -> Status;

        /// Stops the thread until resume(), at the next place where it looks at its signals.
        ///
        /// Behavior: that is its way back to user mode, or the start of its entry; an interruptible
        /// wait ends for it. A thread not yet started stays so.
        ///
        /// Returns:
        ///   - Ok: always.
        auto suspend() -> Status {
            return suspend_or_kill(SuspendOrKillOp::Suspend);
        }

        /// Ends the thread at the next place where it looks at its signals.
        ///
        /// Behavior: the places are suspend()'s, and a suspended thread ends where it stopped. A
        /// thread not yet started is Dead at once and never runs: its joiner is told, and a detached
        /// one is freed.
        ///
        /// Returns:
        ///   - Ok: always.
        auto kill() -> Status {
            return suspend_or_kill(SuspendOrKillOp::Kill);
        }

        /// Both take a copy of the mask, so a temporary built at the call site (`CpuMask::of(n)`)
        /// is fine.
        auto set_cpu_affinity_hard(CpuMask const &) -> void;

        auto set_cpu_affinity_soft(CpuMask const &) -> void;

        auto override_base_profile(BaseProfile const &profile) -> void;

        /// Makes this the kernel thread of a user thread, running in |aspace|.
        ///
        /// Behavior: detaches it, as its end is the callbacks' to learn and nobody's to join.
        ///
        /// Pre:
        ///   - The thread is Initial, and the caller starts it before anyone can kill it.
        ///   - |callbacks| and |aspace| live until UserThreadCallbacks::on_destroy().
        auto attach_user_thread(UserThreadCallbacks &callbacks, mm::VmAspace &aspace) -> void;

        /// The callbacks of the user thread this one runs, or null for a kernel thread.
        ///
        /// Behavior: never changes once the thread is started. Raw: a caller that runs on this
        /// thread has them for as long as it looks.
        FORCE_INLINE
        auto user_callbacks() const -> UserThreadCallbacks * {
            return m_user_callbacks;
        }

        FORCE_INLINE
        auto is_user_thread() const -> bool {
            return m_user_callbacks != nullptr;
        }

        /// The |T| this thread keeps in the slot |T| names, or null.
        ///
        /// Behavior: takes no lock, since only the thread itself looks there or writes it
        /// (SlotScope).
        template <typename T>
        FORCE_INLINE
        auto slot() const -> T * {
            return static_cast<T *>(m_slots[std::to_underlying(T::THREAD_SLOT)]);
        }

        /// Keeps |value| in the running thread's slot for the scope's length.
        ///
        /// A pointer left behind by a local of the call that opened the scope would send the next
        /// reader on this thread into a dead stack frame.
        template <typename T>
        class SlotScope final {
          public:
            [[nodiscard]]
            SlotScope(Thread &thread, T &value)
                : m_slot(thread.m_slots[std::to_underlying(T::THREAD_SLOT)]) {
                DEBUG_ASSERT(m_slot == nullptr, "a thread slot is filled twice");
                m_slot = &value;
            }

            USTL_NO_MOVEABLE_AND_COPYABLE(SlotScope);

            ~SlotScope() {
                m_slot = nullptr;
            }

          private:
            void *&m_slot;
        };

        /// The followings is a group of accessor.
        FORCE_INLINE
        auto tid() -> KoId {
            return m_tid;
        }

        /// The thread's state at the moment of the read.
        ///
        /// Behavior: takes no lock. Under the PI lock the answer holds, but for Ready and Running,
        /// which the scheduler exchanges under its run queue's lock alone.
        TA_NO_THREAD_SAFETY_ANALYSIS
        FORCE_INLINE
        auto state() const -> State {
            return ktl::read_once(m_state);
        }

        /// The signals pending at the moment of the read.
        ///
        /// Behavior: takes no lock: a thread looks at its own on its way to user mode while another
        /// CPU may be raising one.
        TA_NO_THREAD_SAFETY_ANALYSIS
        FORCE_INLINE
        auto signals() const -> ThreadSignals {
            return ktl::read_once(m_signals);
        }

        /// Makes |aspace| the address space this thread runs in.
        ///
        /// Pre:
        ///   - The thread has not been started, or is the caller, which loads |aspace| itself: the
        ///     switch loads an address space only when it differs from the one it believes loaded.
        FORCE_INLINE
        auto set_aspace(mm::VmAspace *aspace) -> void {
            m_aspace = aspace;
        }

        auto aspace() -> mm::VmAspace * {
            return m_aspace;
        }

        FORCE_INLINE
        auto kernel_stack() -> mm::Stack & {
            return m_stack;
        }

        FORCE_INLINE
        auto last_cpu() const -> CpuNum {
            return m_scheduler_state.last_cpu();
        }

        FORCE_INLINE
        auto curr_cpu() const -> CpuNum {
            return m_scheduler_state.curr_cpu();
        }

        FORCE_INLINE
        auto is_state_dead() const -> bool {
            return state() == State::Dead;
        }

        FORCE_INLINE
        auto is_state_initial() const -> bool {
            return state() == State::Initial;
        }

        FORCE_INLINE
        auto is_state_ready() const -> bool {
            return state() == State::Ready;
        }

        FORCE_INLINE
        auto is_state_parked() const -> bool {
            return state() == State::Parked;
        }

        FORCE_INLINE
        auto is_state_running() const -> bool {
            return state() == State::Running;
        }

        FORCE_INLINE
        auto is_state_suspended() const -> bool {
            return state() == State::Suspended;
        }

        /// Whether a wake may make the thread Ready: it was never started, or it waits.
        FORCE_INLINE
        auto is_state_wakeable() const -> bool {
            auto const now = state();
            return now == State::Initial || now == State::Parked || now == State::Suspended;
        }

        FORCE_INLINE
        auto is_state_runnable() const -> bool {
            auto const now = state();
            return now == State::Ready || now == State::Running;
        }

        /// Whether the thread is past the point where it can be given anything to own.
        FORCE_INLINE
        auto is_state_leaving() const -> bool {
            return state() >= State::Dying;
        }

        /// Whether this thread is a per-CPU idle thread.
        ///
        /// Behavior: the answer never changes once the thread can run, so any CPU may ask with no
        /// lock held.
        FORCE_INLINE
        auto is_idle_thread() const -> bool {
            return m_is_idle;
        }

        FORCE_INLINE
        auto name() const -> char const * {
            return m_name.data();
        }

        /// Both accessors carry TA_RETURN_CAPABILITY so the TA_GUARDED members below, which name
        /// the lock through the accessor, are seen as protected by the capability a caller's Guard
        /// takes.
        TA_RETURN_CAPABILITY(m_resource_lock)
        FORCE_INLINE auto get_resource_lock() -> lockdep::Lock<sync::SpinLock> & {
            return m_resource_lock;
        }

        TA_RETURN_CAPABILITY(m_pi_lock)
        FORCE_INLINE auto get_pi_lock() -> lockdep::Lock<sync::ChainLock> & {
            return m_pi_lock;
        }

        FORCE_INLINE
        auto waiter_state() -> WaiterState & {
            return m_waiter_state;
        }

        FORCE_INLINE
        auto preemption_state() -> PreemptionState & {
            return m_preemption_state;
        }

        FORCE_INLINE
        auto alloc_state() -> mm::AllocState & {
            return m_alloc_state;
        }

        [[nodiscard]]
        FORCE_INLINE
        auto lock_context() -> lockdep::LockContext & {
            return m_lock_context;
        }

        [[nodiscard]]
        FORCE_INLINE
        auto lock_context() const -> lockdep::LockContext const & {
            return m_lock_context;
        }

        /// The slot logz4 keeps this thread's current log domain in; see
        /// m_log_domain.
        FORCE_INLINE
        auto log_domain() -> logz4::Domain const *& {
            return m_log_domain;
        }

        FORCE_INLINE
        auto check_kill_signal() const -> bool {
            return !!(signals() & ThreadSignals::Kill);
        }

        FORCE_INLINE
        auto check_kill_or_suspend_signal() const -> Status {
            auto const pending = signals();
            if (!!(pending & ThreadSignals::Kill)) {
                return Status::InternalIrqKilled;
            }
            if (!!(pending & ThreadSignals::Suspend)) {
                return Status::InternalIrqRetry;
            }

            return Status::Ok;
        }

      private:
        enum class Flags : u32 {
            None = 0,
            Interruptible = 0_bit,
            SignalPending = 1_bit,
            Detached = 2_bit,
            Restricted = 4_bit,

            /// A join() has claimed the right to reap this thread. Never set
            /// together with Detached: exactly one party frees a thread, the
            /// thread itself (Detached) or its one joiner (Joined).
            Joined = 5_bit,

            NoFree = 30_bit,
        };
        USTL_ENABLE_INNER_ENUM_BITMASK(Flags);

        static auto switch_thread(Self *curr, Self *next) -> void;

        FORCE_INLINE
        static auto of(SchedulerState *se) -> Self * {
            return ustl::mem::container_of(se, &Self::m_scheduler_state);
        }

        FORCE_INLINE
        static auto of(ArchThread *arch) -> Self * {
            return ustl::mem::container_of(arch, &Self::m_arch_thread);
        }

        FORCE_INLINE
        static auto of(WaiterState *waiter) -> Self * {
            return ustl::mem::container_of(waiter, &Self::m_waiter_state);
        }

        Thread(KoId tid, char const *name, BaseProfile const &profile);

        ~Thread();

        FORCE_INLINE
        auto scheduler_state() -> SchedulerState & {
            return m_scheduler_state;
        }

      public:
        /// The thread's scheduling state, for anyone to read.
        ///
        /// Behavior: takes no lock, so what another CPU writes may be stale by the time it is read.
        FORCE_INLINE
        auto scheduler_state() const -> SchedulerState const & {
            return m_scheduler_state;
        }

      private:
        /// Ready and Running are exchanged by the scheduler under the run queue's lock, which a
        /// preemption holds without the PI lock. Into and out of the two goes under the PI lock.
        TA_NO_THREAD_SAFETY_ANALYSIS
        FORCE_INLINE
        auto set_state_ready() -> void {
            ktl::write_once(m_state, State::Ready);
        }

        TA_NO_THREAD_SAFETY_ANALYSIS
        FORCE_INLINE
        auto set_state_running() -> void {
            ktl::write_once(m_state, State::Running);
        }

        TA_REQUIRES(get_pi_lock()) FORCE_INLINE auto set_state_parked() -> void {
            ktl::write_once(m_state, State::Parked);
        }

        TA_REQUIRES(get_pi_lock()) FORCE_INLINE auto set_state_suspended() -> void {
            ktl::write_once(m_state, State::Suspended);
        }

        TA_REQUIRES(get_pi_lock()) FORCE_INLINE auto set_state_dying() -> void {
            ktl::write_once(m_state, State::Dying);
        }

        TA_REQUIRES(get_pi_lock()) FORCE_INLINE auto set_state_dead() -> void {
            ktl::write_once(m_state, State::Dead);
        }

        TA_REQUIRES(get_pi_lock()) FORCE_INLINE
        auto raise_signal(ThreadSignals signal) -> void {
            ktl::write_once(m_signals, m_signals | signal);
        }

        TA_REQUIRES(get_pi_lock()) FORCE_INLINE
        auto clear_signal(ThreadSignals signal) -> void {
            ktl::write_once(m_signals, m_signals & ~signal);
        }

        /// Makes this thread a per-CPU idle thread, for good.
        ///
        /// Pre:
        ///   - No CPU has run the thread, and none can yet.
        FORCE_INLINE
        auto mark_idle() -> void {
            m_is_idle = true;
        }

        TA_REQUIRES(get_pi_lock()) FORCE_INLINE auto set_flag_nofree() -> void {
            m_flags |= Flags::NoFree;
        }

        // ObjectCache<Thread> placement-news and destroys T; Thread's
        // constructor and destructor stay private otherwise.
        friend class mm::ObjectCache<Thread>;

        friend ArchThread;
        friend IdlePowerThread;

        friend Scheduler;
        // Discipline schedulers translate queued SchedulerState nodes back to their owning Thread.
        friend ISchedule;
        friend FairScheduler;
        friend DeadlineScheduler;

        friend WaitQueueBase;
        friend WaitQueue;
        friend OwnedWaitQueue;
        // The scheduler's kernel tests read and write a thread's scheduling state.
        friend struct SchedulerTestAccess;

        [[noreturn]]
        static auto trampoline() -> void;

        enum class SuspendOrKillOp {
            Suspend,
            Kill,
        };
        auto suspend_or_kill(SuspendOrKillOp) -> Status;

        /// What one go at suspend_or_kill() came to.
        enum class SuspendOrKillResult {
            /// A queue's lock on the way was held: go again from what the thread does by then.
            Retry,
            Done,
            /// The thread was never started and is Dead: no switch off it will let go of it.
            NeverStarted,
        };
        auto try_suspend_or_kill(SuspendOrKillOp) -> SuspendOrKillResult;

        auto destroy() -> void;

        /// Tells the joiner of a joinable thread, or queues a detached one to be destroyed.
        ///
        /// Behavior: nothing may touch the thread after it.
        ///
        /// Pre:
        ///   - Called once, by the switch away from the exited thread, with on_cpu() cleared, or by
        ///     the kill of one that was never started.
        auto let_go_after_exit() -> void;

        static auto reap(Dpc *dpc) -> void;

        auto erase_from_global_list() -> void;

        auto erase_from_global_list_locked() -> void;

        gktl::Canary m_canary{this};

        /// Under the PI lock: every path that changes the thread's fate already holds it (detach(),
        /// Current::exit(), suspend_or_kill(), resume()). Detached and Joined change after the
        /// thread is published; NoFree is set before it is.
        Flags m_flags TA_GUARDED(get_pi_lock());

        /// Written once by spawn_etc()/init_first() before the thread is published, then touched
        /// only by the context switch, which one CPU at a time does to a thread
        /// (SchedulerState::on_cpu()). No lock is taken by any reader, and none is needed.
        ArchThread m_arch_thread;
        Name m_name;

        /// The one address space the thread runs in: what the switch loads and a fault is resolved
        /// in. A kernel thread's is the kernel's.
        mm::VmAspace *m_aspace;

        /// See user_callbacks().
        UserThreadCallbacks *m_user_callbacks;

        /// See slot().
        void *m_slots[NUM_THREAD_SLOTS]{};

        /// As m_arch_thread: set up before publication, afterwards only its top is read (TSS.sp0 on
        /// the switch, the AP bring-up stack); kernel_stack() hands out a reference for that.
        mm::Stack m_stack;

        /// Using a KoId if kernel thread, otherwise an user-space thread id
        /// the layer above gave it.
        KoId m_tid;

        /// Guards what the thread holds, such as its memory allocation policy, which may be
        /// replaced only under this lock, as opposed to its place in the PI graph, which is the PI
        /// lock's (see m_owned_wait_queues). Taken IrqSave, like every spin lock in the tree: one
        /// of its holders, mm's thread_policy(), runs on the frame-allocation path, which the page
        /// fault path reaches with interrupts already off.
        lockdep::Lock<sync::SpinLock> m_resource_lock{
            lockdep::lock_class<struct ThreadResourceLock>};

        /// See state() for the one exception to the lock, and for who reads it without.
        State m_state TA_GUARDED(get_pi_lock());

        /// Written only by mark_idle(), before the thread can run, and read with no lock. Not one
        /// of m_flags: join() and detach() write that word while a CPU asks is_idle_thread().
        bool m_is_idle;
        [[maybe_unused]]
        u16 m_padding0{};

        ThreadSignals m_signals TA_GUARDED(get_pi_lock());

        /// The sampler's request to walk this thread's user stack on its way
        /// back to user space, kept here, opaque, while ThreadSignals::
        /// SampleStack is raised (request_stack_sample()).
        sampler::StackSampleRequest m_stack_sample;

        /// Held with interrupts off by every holder: a sleep's timeout takes the sleeper's from its
        /// timer callback. A holder whose scope reaches reschedule_common(), or that may ask this
        /// CPU for a reschedule under the lock, holds preemption off as well
        /// (IrqSaveAndPreemptDisable), so that request waits until the lock is dropped; one for
        /// another CPU is sent at once, or when eager reschedules are back on.
        lockdep::Lock<sync::ChainLock> m_pi_lock{
            lockdep::lock_class<struct ThreadPiLock,
                                lockdep::ValidationOptions::ActiveListDisabled>};

        /// Written under two locks. What the scheduler queues, picks and charges by is the run
        /// queue lock's of the CPU the thread is on (`Scheduler::get_lock()` on
        /// `Scheduler::of(curr_cpu())`). The base and inherited profile and the affinity are the PI
        /// lock's, and the effective profile is written under both (Scheduler::Pi::common()).
        /// Placement and on_cpu() are atomics with rules of their own. Not TA_GUARDED: the analysis
        /// needs a capability expression, and which run queue this thread is on is a value read out
        /// of the state itself.
        SchedulerState m_scheduler_state;
        PreemptionState m_preemption_state;

        /// Self-synchronising: the exit side writes the retcode under the PI lock and later signals
        /// TaskState::exited(), the join side waits on that event and reads the retcode after it
        /// returns, so the event's own lock orders the two. There is no global thread lock to put
        /// it under.
        TaskState m_task_state;
        WaiterState m_waiter_state;
        mm::AllocState m_alloc_state;

        /// Destroys the thread, if it is detached when it exits. Its own, not on the stack it
        /// frees, so that the queue it waits in reads no memory the thread has given back.
        Dpc m_reap_dpc{&Self::reap, this};

        /// The logz4::LogDomain scope this thread is in, or null: what every line it logs through
        /// the free functions is attributed to. Per thread, not per CPU, because a thread can sleep
        /// inside a scope (kshell does, waiting on the serial port) and whatever runs on its CPU
        /// meanwhile has not entered it. Unguarded: the thread itself is the only writer and the
        /// only reader; an interrupt that arrives meanwhile gets a slot of its own
        /// (kernel/lib/logz4/kernel.cpp).
        logz4::Domain const *m_log_domain = nullptr;

        /// The wait queues this thread owns: the outgoing edges of its node in the profile
        /// inheritance graph. Under the PI lock, not the resource lock: every walk of a PI chain
        /// (thread, owned queue, that queue's owner, ...) arrives at a thread holding only its PI
        /// lock, which OwnedWaitQueue::assign_owner asserts before it touches an owner. An edge set
        /// under a second lock would make each hop take two locks of different classes, and the
        /// back-off protocol orders a single lock class only. The PI lock covers the thread's edges
        /// in the inheritance graph; the resource lock covers what the thread holds, and no PI walk
        /// takes it.
        OwnedWaitQueue::List m_owned_wait_queues TA_GUARDED(get_pi_lock());

        /// [Optional] Available on LockDep enabled.
        [[no_unique_address]]
        lockdep::LockContext m_lock_context;

        ustl::collections::intrusive::ListMemberHook<> m_spawned_hook;
        USTL_DECLARE_HOOK_OPTION(Self, m_spawned_hook, SpawnedListOption);
        USTL_DECLARE_LIST(Thread, SpawnedList, Thread::SpawnedListOption);

        ustl::collections::intrusive::ListMemberHook<> m_migrating_hook;
        USTL_DECLARE_HOOK_OPTION(Self, m_migrating_hook, MigratingListOption);

        ustl::collections::intrusive::ListMemberHook<> m_unpark_hook;
        USTL_DECLARE_HOOK_OPTION(Self, m_unpark_hook, UnparkListOption);

        static SpawnedList SPAWNED_THREADS;

        /// Always taken with interrupts off (`Guard guard{lock, IrqSave}`), because
        /// Thread::Current::exit() takes it with interrupts off: a dying Detached thread (every
        /// user thread is one) unlinks itself from inside exit()'s interrupts-off, preemption-off,
        /// PI-locked section. If spawn_etc() on the same CPU held this lock with interrupts on, a
        /// tick could preempt it mid-section and the exiting thread would spin on a lock whose
        /// holder sits in this CPU's run queue, which never reschedules while it spins. Another CPU
        /// taking the holder (Scheduler::Balancer::steal_work()) does not save this. Once any holder
        /// runs with interrupts off, all of them must.
        static lockdep::Lock<sync::SpinLock> SPAWNED_THREADS_LOCK;

      public:
        USTL_DECLARE_LIST(Thread, MigratingList, Thread::MigratingListOption);
        USTL_DECLARE_LIST(Thread, UnparkList, Thread::UnparkListOption);
    };

#pragma clang diagnostic pop

    class Thread::Current: public mm::CpuLocal::Current<Thread *> {
      public:
        template <typename DurationT>
        FORCE_INLINE
        static auto sleep_for(DurationT duration, Interruptible interruptible) -> Status {
            return sleep_for(duration_cast<Duration>(duration), interruptible);
        }

        static auto sleep_for(Duration, Interruptible) -> Status;

        static auto sleep_etc(time::Deadline const &, Interruptible, TimePoint<> now) -> Status;

        static auto sleep_until(time::Deadline const &, Interruptible) -> Status;

        /// Ends the boot thread: the boot CPU goes on as its idle thread, on that thread's stack.
        ///
        /// Pre:
        ///   - The caller is the boot thread, and task::init() has run.
        INIT_CODE [[noreturn]]
        static auto become_idle() -> void;

        static auto do_suspend() -> void;

        /// Does what has to be done before the running thread is back in ring 3: gives the CPU up
        /// if a thread that outranks it waits, and acts on its signals.
        ///
        /// Behavior: looks again until nothing is left. A Kill exits the thread, and then this does
        /// not return.
        ///
        /// Pre:
        ///   - Interrupts are off, and stay off until the return, so that nothing is added after
        ///     the last look.
        static auto process_pending_work() -> void;

        /// The sampling timer interrupted the running thread in user space and asks for its user
        /// stack. Keeps |request| and raises SampleStack, which process_pending_work() acts on
        /// before the thread returns to user space: the user stack can be read there, with
        /// interrupts on, but not in the interrupt. Interrupt context, on the thread's own CPU.
        static auto request_stack_sample(sampler::StackSampleRequest request) -> void;

        /// Has the running user thread's callbacks decide about |context|, which it raised in user
        /// mode and the architecture cannot resolve.
        ///
        /// Returns:
        ///   - Resume: the thread goes back to user mode.
        ///   - End: the thread exits when the caller next processes its signals.
        ///
        /// Pre:
        ///   - Interrupts are on: the callbacks may block.
        [[nodiscard]]
        static auto on_user_exception(ExceptionContext const &context) -> ExceptionOutcome;

        static auto kill() -> void;

        static auto set_name(char const *name) -> void;

        [[noreturn]]
        static auto exit(i32 retcode) -> void;

        /// Preempts the current thread from an interrupt; interrupts have been disabled.
        static auto preempt() -> void;

        /// Reschedules the current thread from non-atomic context; interrupts have been disabled.
        static auto reschedule() -> void;

        static auto yield() -> void;

        /// Gives the CPU to |next|, which is queued on this one.
        ///
        /// Behavior: |next| is picked at the reschedule this call makes, ahead
        /// of what the discipline would choose. The caller stays queued. |next|
        /// must stay a valid thread for the length of the call.
        ///
        /// Returns:
        /// - Ok: |next| ran before the caller ran again.
        /// - BadState: |next| is the caller, not queued on this CPU, or of another
        ///   discipline. Nothing was done.
        static auto yield_to(Self *next) -> Status;

        static auto migrate_to(CpuNum dest) -> void;

        static auto page_fault(VirtAddr va, mm::VmFault::Cause cause) -> Status;

        static auto soft_fault(VirtAddr va, mm::VmFault::Cause cause) -> Status;

        /// Through get(), like every accessor below: CpuLocal::read() takes a CPU_LOCAL variable
        /// itself, never a field reached through one, since `CURRENT_INSTANCE->m_tid` dereferences
        /// the template copy, a null pointer.
        FORCE_INLINE
        static auto tid() -> KoId {
            return Thread::Current::get()->tid();
        }

        FORCE_INLINE
        static auto alloc_state() -> mm::AllocState & {
            return Thread::Current::get()->alloc_state();
        }

        FORCE_INLINE
        static auto waiter_state() -> WaiterState & {
            return Thread::Current::get()->waiter_state();
        }

        FORCE_INLINE
        static auto scheduler_state() -> SchedulerState & {
            return Thread::Current::get()->scheduler_state();
        }

        FORCE_INLINE
        static auto preemption_state() -> PreemptionState & {
            return Thread::Current::get()->preemption_state();
        }

        FORCE_INLINE
        static auto aspace() -> mm::VmAspace * {
            return Thread::Current::get()->aspace();
        }

      private:
        template <typename F>
        static auto fault(VirtAddr va, F &&f) -> Status;
    };

} // namespace task
} // namespace ours

#endif // #ifndef OURS_TASK_THREAD_HPP
