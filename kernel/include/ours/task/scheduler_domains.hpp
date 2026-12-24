/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// The scheduling domains of each CPU: the tiers of CPUs it looks at for work. The scheduler reads
/// this table and nothing else to know what is near; where it comes from is domains.cpp's business,
/// so Scheduler::Balancer::steal_work() never asks the memory manager about nodes. The numbers that
/// steer the walk are StealPolicy's.
#ifndef OURS_TASK_SCHEDULER_DOMAINS_HPP
#define OURS_TASK_SCHEDULER_DOMAINS_HPP 1

#include <ours/chrono.hpp>
#include <ours/types.hpp>

#include <sched_domain/sched_domain.hpp>

namespace ours::task {
/// |cpu|'s tiers, nearest first, the CPU itself in none of them. Built once, at
/// InitLevel::Threading, before any CPU but the first runs the scheduler, and read-only after: no
/// lock. Empty before that, so a look for work finds nothing. A CPU placed on another node later
/// (CpuNodeMap::move()) does not change it (item 35 of docs/repairs/261103/kernel-task-sched.md).
[[nodiscard]]
auto domains_of(CpuNum cpu) -> sched_domain::Domains const &;

/// The numbers that steer a look for threads to take: whether it happens, how deep a queue must be
/// to be worth taking from and how many threads a look takes, each by tier kind (sched_domain::Knob
/// names them and says what each may be).
///
/// Given a first value from the boot options (kernel.sched.steal.<name>) when the domains are
/// built, and changeable while the machine runs by the boot hook, the console command
/// `steal.policy` and the tests, which run alone because a test's restore would overwrite a setting
/// made meanwhile.
///
/// Each knob is a word of its own, written and read relaxed, because each alone is a complete and
/// valid setting: a look that reads the new threshold with the old batch is one of the settings
/// someone could have asked for, and a look reads a tier's pair once. What a setting touches is a
/// hint confirmed under a lock afterwards, and the range of each (sched_domain::knob_info()) keeps
/// it meaningful; the code that uses a value clamps it as well.
///
/// Before the domains are built every knob reads 0, not enabled.
class StealPolicy {
  public:
    /// |knob|'s value now.
    [[nodiscard]]
    static auto get(sched_domain::Knob knob) -> usize;

    /// Sets |knob| to |value| if the knob accepts it, and says whether it did;
    /// a value out of range changes nothing.
    [[nodiscard]]
    static auto set(sched_domain::Knob knob, usize value) -> bool;

    /// Whether a CPU looks for threads to take: its idle thread, or a call on
    /// its scheduler from another CPU.
    [[nodiscard]]
    static auto enabled() -> bool {
        return 0 != get(sched_domain::Knob::Enabled);
    }

    /// How many threads a CPU of a tier of |kind| must hold, the one it runs
    /// counted, to be taken from.
    [[nodiscard]]
    static auto min_runnable(sched_domain::TierKind const kind) -> usize {
        return get(sched_domain::min_runnable_knob(kind));
    }

    /// How often a CPU that stays busy looks for a busier one; zero for never.
    [[nodiscard]]
    static auto balance_period() -> Milliseconds {
        return Milliseconds(get(sched_domain::Knob::BalancePeriodMs));
    }

    /// The most threads one look takes from a tier of |kind|.
    [[nodiscard]]
    static auto max_batch(sched_domain::TierKind const kind) -> usize {
        return get(sched_domain::max_batch_knob(kind));
    }
};
} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULER_DOMAINS_HPP
