/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULE_HPP
#define OURS_TASK_SCHEDULE_HPP 1

#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/types.hpp>

#include <span>

#include <ustl/function/function.hpp>
#include <ustl/option.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::task {
class Thread;
} // namespace ours::task

namespace ours::task::sched {

/// [[=bits::Enumask]]
enum class EnqueueOptions {
    None,

    /// Paired with DequeueOptions::Sleep. Marks a thread joining the runnable set on wakeup.
    WakeUp = 1_bit,

    /// The thread arrives from another run queue. Scheduler::attach_thread() adds it for one that
    /// is Migrating.
    Migrated = 2_bit,

    /// Paired with DequeueOptions::Save.
    Restore = 3_bit,

    /// Paired with DequeueOptions::Simulate. An enqueue that inserts nothing. Read by no
    /// discipline.
    Simulate = 4_bit,

    /// The thread goes to the front of the queue. Read by no discipline.
    Front = 10_bit,

    Initial = 11_bit,

    /// The thread stays on this CPU. Read by no discipline: a wakeup is kept on the calling CPU
    /// with UnparkOptions::ThisCpu.
    ThisCpu = 12_bit,
};
USTL_ENABLE_ENUM_BITMASK(EnqueueOptions);

/// [[=bits::Enumask]]
enum class DequeueOptions {
    None,

    /// Paired with EnqueueOptions::WakeUp. Marks a thread leaving the runnable set to block.
    Sleep = 1_bit,

    /// The thread leaves for another run queue. Passed by no caller: Scheduler::detach_thread()
    /// passes None.
    Migrating = 2_bit,

    /// Paired with EnqueueOptions::Restore.
    Save = 3_bit,

    /// Paired with EnqueueOptions::Simulate. A dequeue that takes nothing out. Read by no
    /// discipline.
    Simulate = 4_bit,

    /// The thread leaves the queue without delay.
    Delayed = 10_bit,
};
USTL_ENABLE_ENUM_BITMASK(DequeueOptions);

/// Trigger context for a cross-CPU discipline balance pass.
enum class BalanceMode : u8 {
    Idle,
    Periodic,
};

/// Per-CPU scheduling discipline contract owned by outer `Scheduler`.
///
/// Each concrete instance directly owns its discipline's per-CPU run queue and balancing hints.
/// Queue mutations execute under the owning CPU's run queue lock, while outer `Scheduler` owns
/// every lock acquisition, migration handoff, and reschedule interrupt.
class ISchedule {
  public:
    /// Callback bridge through which an unlocked `balance()` asks outer `Scheduler` to lock a
    /// source CPU, select movable waiting threads of this discipline, and migrate the batch.
    class Puller {
      public:
        using IsMovableFn = ustl::function::Function<bool(Thread const &)>;
        using SelectFn = ustl::function::Function<usize(ISchedule &victim_schedule,
                                                        IsMovableFn const &is_movable,
                                                        std::span<Thread *> out_batch)>;

        /// The CPU pulling waiting threads toward itself.
        [[nodiscard]]
        FORCE_INLINE
        auto thief_cpu() const -> CpuNum {
            return m_thief;
        }

        /// The candidate CPUs permitted as pull sources during this balance pass.
        [[nodiscard]]
        FORCE_INLINE
        auto allowed_victims() const -> CpuMask const & {
            return m_allowed_victims;
        }

        /// Records that the discipline passed its policy and rate-limit gates and began scanning
        /// topology domains.
        auto note_look() -> void;

        /// Locks |victim|, invokes |select| on its schedule for this discipline, and migrates the
        /// chosen threads.
        ///
        /// Returns:
        ///   - None: |victim| was inactive or |select| chose zero threads.
        ///   - Some: the number of threads attached to `thief_cpu()`, or 0 if routed elsewhere.
        [[nodiscard]]
        auto pull_from(CpuNum victim, SelectFn const &select) -> ustl::Option<usize>;

      private:
        friend class task::Scheduler;

        Puller(CpuNum const thief, DisciplineKind const discipline, CpuMask const &allowed_victims,
               bool &looked, TimePoint<> &look_start)
            : m_thief(thief)
            , m_discipline(discipline)
            , m_allowed_victims(allowed_victims)
            , m_looked(looked)
            , m_look_start(look_start) {}

        CpuNum m_thief;
        DisciplineKind m_discipline;
        CpuMask m_allowed_victims;
        bool &m_looked;
        TimePoint<> &m_look_start;
    };

    /// Inserts |thread| into this discipline's active set with |options|.
    virtual auto enqueue_thread(Thread &thread, EnqueueOptions options) -> void = 0;

    /// Removes |thread| from this discipline's active set according to |options|.
    ///
    /// Returns:
    ///   - true: |thread| left the discipline's active set.
    ///   - false: an ineligible sleeper remained active under delayed dequeue.
    [[nodiscard]]
    virtual auto dequeue_thread(Thread &thread, DequeueOptions options) -> bool = 0;

    /// Forfeits the remainder of |curr|'s turn while keeping |curr| runnable.
    virtual auto yield_thread([[maybe_unused]] Thread &curr) -> void {}

    /// Nominates |next|, a ready thread queued on this CPU in the same discipline, to run ahead
    /// of regular selection on behalf of |curr|.
    ///
    /// Returns:
    ///   - true: |next| was recorded for the upcoming pick on this CPU.
    ///   - false: directed yield is unsupported by this discipline.
    [[nodiscard]]
    virtual auto yield_to_thread([[maybe_unused]] Thread &curr, [[maybe_unused]] Thread &next)
        -> bool {
        return false;
    }

    /// Selects the next thread of this discipline to run on this CPU, considering |curr|.
    ///
    /// Returns:
    ///   - Non-null: the chosen thread, which may be |curr|.
    ///   - Null: no thread of this discipline is eligible to run.
    [[nodiscard]]
    virtual auto pick_thread(Thread &curr) -> Thread * = 0;

    /// Returns |prev| from the running slot to this discipline's waiting structure if still active.
    virtual auto put_prev_thread(Thread &prev) -> void = 0;

    /// Installs |next| as this discipline's running thread on this CPU.
    virtual auto set_next_thread(Thread &next) -> void = 0;

    /// Charges |elapsed| of execution time to |curr|.
    ///
    /// Returns:
    ///   - true: |curr| exhausted its slice or budget and requires a reschedule.
    ///   - false: |curr| remains within its current allocation.
    [[nodiscard]]
    virtual auto update_thread(Thread &curr, SchedDuration elapsed) -> bool = 0;

    /// The earliest queue-clock instant after |at| when this discipline requires timer
    /// re-evaluation on this CPU.
    ///
    /// Returns:
    ///   - Some: absolute queue-clock deadline for slice expiry, contender eligibility, or budget
    ///     replenishment.
    ///   - None: this discipline needs no timer wakeup on this CPU.
    [[nodiscard]]
    virtual auto next_event([[maybe_unused]] SchedTime at) -> ustl::Option<SchedTime> {
        return ustl::none();
    }

    /// Whether |thread|, woken or migrated into this discipline while |curr| runs in the same
    /// discipline, preempts |curr|.
    [[nodiscard]]
    virtual auto unpark_preempt(Thread &curr, Thread &thread) -> bool = 0;

    /// Whether changing |target|'s effective profile from |old_ep| within this discipline preempts
    /// |curr|.
    [[nodiscard]]
    virtual auto profile_changed(Thread &curr, Thread &target, EffectiveProfile const &old_ep)
        -> bool = 0;

    /// Cleans up discipline-private state after |target| transitions out of this discipline.
    virtual auto switched_from([[maybe_unused]] Thread &target) -> void {}

    /// Finishes |target|'s transition into this discipline and reports whether |curr| is preempted.
    [[nodiscard]]
    virtual auto switched_to([[maybe_unused]] Thread &curr, [[maybe_unused]] Thread &target)
        -> bool {
        return false;
    }

    /// Initializes discipline-specific state on |thread| at spawn time.
    virtual auto on_thread_init([[maybe_unused]] Thread &thread) -> void {}

    /// Records wakeup metadata after |thread| joins this CPU's queue beside |curr| and returns any
    /// peer CPUs not already in |pending| to kick.
    ///
    /// Behavior: |preempted| indicates whether |thread| already claimed a reschedule of this CPU.
    [[nodiscard]]
    virtual auto on_thread_unpark([[maybe_unused]] Thread &curr, [[maybe_unused]] Thread &thread,
                                  [[maybe_unused]] bool preempted,
                                  [[maybe_unused]] CpuMask const &pending) -> CpuMask {
        return {};
    }

    /// Notifies this discipline that |thread| completed migration onto |dest_cpu|.
    virtual auto on_thread_migrated([[maybe_unused]] Thread &thread,
                                    [[maybe_unused]] CpuNum dest_cpu) -> void {}

    /// Returns any idle peer CPUs to kick after |thread|'s affinity widens while queued here.
    [[nodiscard]]
    virtual auto on_thread_affinity_changed([[maybe_unused]] Thread &thread) -> CpuMask {
        return {};
    }

    /// Releases any discipline-scoped state held for |thread| once it is permanently off every CPU
    /// and queue.
    virtual auto on_thread_dead([[maybe_unused]] Thread &thread) -> void {}

    /// Chooses a destination CPU for |thread| unlocked from |prev_cpu| under |options|.
    ///
    /// Pre:
    ///   - |thread|'s hard affinity intersects at least one online CPU.
    [[nodiscard]]
    virtual auto select_thread_cpu(Thread &thread, CpuNum prev_cpu, UnparkOptions options)
        -> CpuNum = 0;

    /// Pulls or redistributes runnable work for this discipline unlocked through |puller|.
    ///
    /// Returns:
    ///   - The number of waiting threads pulled onto `puller.thief_cpu()`.
    [[nodiscard]]
    virtual auto balance([[maybe_unused]] BalanceMode mode, [[maybe_unused]] Puller &puller)
        -> usize {
        return 0;
    }

    /// Notifies this discipline that its owning CPU resumed accepting threads.
    virtual auto on_cpu_online() -> void {}

    /// Notifies this discipline that its owning CPU stopped accepting threads prior to draining.
    virtual auto on_cpu_offline() -> void {}

    /// Visits every movable waiting thread in this discipline until |visit| returns false.
    ///
    /// Behavior: excludes the running thread and any thread reserved for immediate local handoff.
    virtual auto for_each_waiting(ustl::function::Function<bool(Thread &)> const &visit)
        -> void = 0;

  protected:
    ~ISchedule() = default;
};

} // namespace ours::task::sched

#endif // #ifndef OURS_TASK_SCHEDULE_HPP
