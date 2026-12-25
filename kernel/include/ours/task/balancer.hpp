/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_BALANCER_HPP
#define OURS_TASK_BALANCER_HPP 1

#include <ours/cpu_mask.hpp>
#include <ours/mm/cpu_local.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/types.hpp>

#include <sched_domain/sched_domain.hpp>
#include <ustl/option.hpp>

namespace ours::task {
/// Decides which CPU a thread should be on, and when a busy CPU looks for more. It reads the
/// CPUs' counts and loads without their locks and owns no queue: a thread is moved by the
/// Scheduler it asks.
///
/// For each CPU it keeps that CPU's scheduling domains and when the CPU next looks.
class Scheduler::Balancer {
  public:
    using Current = mm::CpuLocal::Current<Balancer>;

    /// This CPU's tiers, nearest first, the CPU itself in none of them.
    ///
    /// Behavior: set once, at InitLevel::Threading, before any CPU but the first runs the
    /// scheduler, and read-only after, so any CPU may read it with no lock. Empty before that, so a
    /// look for work finds nothing. A CPU placed on another node later (CpuNodeMap::move()) does
    /// not change it (item 35 of docs/repairs/261103/kernel-task-sched.md).
    [[nodiscard]]
    auto domains() const -> sched_domain::Domains const & {
        return m_domains;
    }

    /// Gives this CPU its tiers.
    ///
    /// Pre:
    ///   - Called once, at InitLevel::Threading, with no other CPU running the scheduler.
    auto set_domains(sched_domain::Domains const &domains) -> void {
        m_domains = domains;
    }

    /// Takes waiting threads from a busier CPU (steal_work()) when StealPolicy::balance_period()
    /// has passed since this CPU last did.
    ///
    /// Behavior: the end of every slice is a preemption, and there is no tick to do this from.
    ///
    /// Pre:
    ///   - This object is the calling CPU's (Balancer::Current::get()), called from a preemption
    ///     with no run queue lock held.
    auto balance_if_due() -> void;

    /// The CPU for |thread|, which is in no queue: the one its discipline prefers, else one near the
    /// CPU it was last on, among the active CPUs |thread| may run on.
    ///
    /// Behavior: the CPU it was last on if that one is idle, else the first idle CPU of that CPU's
    /// tiers (domains()), nearest first. With none idle the CPU holding the fewest threads, of
    /// equals the one it was on and then the nearer, and a CPU of another node only if it holds two
    /// fewer than any nearer one. A thread that never ran is placed from the calling CPU, and when
    /// no active CPU is one it may run on, the online ones are chosen from. The answer may be out
    /// of date when it is read, so the caller checks it under that CPU's lock.
    ///
    /// Pre:
    ///   - |thread|'s hard affinity includes an online CPU.
    static auto select_target_cpu(Thread *thread) -> CpuNum;

    /// Makes |thief| take queued threads from a CPU of |victims|: as many as bring it up to the
    /// mean load of the CPUs looked at, and no more than the victim holds above that mean.
    ///
    /// Behavior: the tiers of |thief|'s scheduling domains are tried nearest first (domains()), and
    /// the victim of a tier is its most loaded CPU among those holding as many threads as
    /// StealPolicy asks of that tier, the mean being over |thief| and every CPU of the tiers so
    /// far. The first thread may go past both limits: any for a |thief| with nothing to run, and
    /// for a busy one, one that leaves the victim no lighter than |thief|. No run queue lock may be
    /// held, and calls for one thief are not serialised, so two together can take twice what the
    /// mean calls for.
    ///
    /// Returns:
    ///   - The number of threads it queued on |thief|.
    ///   - 0: stealing is off, |thief| is not active, or nothing was worth taking.
    [[nodiscard]]
    static auto steal_work(CpuNum thief, CpuMask const &victims) -> usize;

    /// An idle CPU to wake so that it takes a thread from |busy|, or none.
    ///
    /// Behavior: looked for when |busy| holds as many threads as StealPolicy asks of the tier the
    /// idle CPU is in, nearest tier first, among the active CPUs |waiter| may run on that are not
    /// in |except|. The counts and masks are read without locks, so the answer is a hint: a CPU
    /// woken for nothing halts again.
    ///
    /// Returns:
    ///   - The CPU.
    ///   - none: stealing is off, or no such CPU.
    [[nodiscard]]
    static auto idle_cpu_for(Thread &waiter, CpuNum busy, CpuMask const &except)
        -> ustl::Option<CpuNum>;

    /// The number of times steal_work() has looked for threads for |cpu|.
    [[nodiscard]]
    static auto num_steal_looks(CpuNum cpu) -> u64;

    /// The number of threads steal_work() has queued on |cpu|.
    [[nodiscard]]
    static auto num_steals(CpuNum cpu) -> u64;

    /// The nanoseconds of the steady clock that looks for |cpu| have taken in all.
    ///
    /// Behavior: the time a victim's lock was held is part of it, and about one read of the clock,
    /// which an emulator makes slow. A look with stealing off is not counted.
    [[nodiscard]]
    static auto steal_nanoseconds(CpuNum cpu) -> u64;

    /// The nanoseconds of the longest look for |cpu|, counted as steal_nanoseconds() counts.
    [[nodiscard]]
    static auto longest_steal_nanoseconds(CpuNum cpu) -> u64;

  private:
    /// The CPU of |candidates| to queue a thread on that was last on |from|, as
    /// select_target_cpu() ranks them, or INVALID_CPU_NUM if the tiers of |from| and |from| itself
    /// name none of them.
    static auto pick_near(CpuNum from, CpuMask const &candidates) -> CpuNum;

    /// Asks |ask| about each of this CPU's tiers, nearest first, giving it the tier's kind and its
    /// CPUs that are in |among|, and answers the first answer that is not none, or none.
    template <typename F>
    auto first_of_tiers(CpuMask const &among, F ask) const
        -> std::invoke_result_t<F &, sched_domain::TierKind, CpuMask const &>;

    sched_domain::Domains m_domains{};

    /// When this CPU next looks for a busier one. Read and written by this CPU alone.
    TimePoint<> m_next_balance{};
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_BALANCER_HPP
