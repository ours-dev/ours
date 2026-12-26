/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/cpu.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/balancer.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <gktl/counter.hpp>
#include <sched_domain/sched_domain.hpp>

namespace ours::task {
namespace {
    GKTL_COUNTER(SCHEDULE_STEAL_LOOKS, "schedule.steal_looks");
    GKTL_COUNTER(SCHEDULE_STEALS, "schedule.steals");
    GKTL_COUNTER(SCHEDULE_STEAL_NS, "schedule.steal_ns");
    GKTL_COUNTER_DEFINE(SCHEDULE_STEAL_MAX_NS, "schedule.steal_max_ns", Max);

    class StealTimer final {
      public:
        explicit StealTimer(CpuNum const cpu) : m_cpu(cpu), m_start(time::SteadyClock::now()) {}
        StealTimer(StealTimer const &) = delete;
        auto operator=(StealTimer const &) -> StealTimer & = delete;

        ~StealTimer() {
            auto const ns =
                static_cast<isize>(Nanoseconds(time::SteadyClock::now() - m_start).count());
            SCHEDULE_STEAL_NS.add(m_cpu, ns);
            SCHEDULE_STEAL_MAX_NS.max(m_cpu, ns);
        }

      private:
        CpuNum m_cpu;
        decltype(time::SteadyClock::now()) m_start;
    };

    struct Terms {
        Weight thief_load;
        bool thief_is_idle;
        Weight mean;
        usize min_runnable;
        usize max_batch;
    };
} // namespace

auto Scheduler::Balancer::balance_if_due() -> void {
    if (!StealPolicy::enabled()) {
        return;
    }
    auto const period = StealPolicy::balance_period();
    if (period.count() == 0) {
        return;
    }
    auto const now = time::SteadyClock::now();
    if (now < m_next_balance) {
        return;
    }
    m_next_balance = now + period;
    auto _ = steal_work(mm::CpuLocal::current_cpu(), Cpu::online_mask());
}

auto Scheduler::Balancer::select_target_cpu(Thread *thread) -> CpuNum {
    DEBUG_ASSERT(thread);

    auto &se = thread->scheduler_state();
    auto const from = thread->is_state_initial() ? mm::CpuLocal::current_cpu() : se.curr_cpu();
    auto &affinity = se.cpu_affinity();

    auto target_cpu = pick_near(from, affinity.get_available_mask(Scheduler::peek_active_mask()));
    if (target_cpu != INVALID_CPU_NUM) {
        return target_cpu;
    }

    target_cpu = pick_near(from, affinity.get_available_mask(Cpu::online_mask()));
    DEBUG_ASSERT(target_cpu != INVALID_CPU_NUM, "no online CPU the thread may run on");
    return target_cpu;
}

auto Scheduler::Balancer::pick_near(CpuNum const from, CpuMask const &candidates) -> CpuNum {
    struct Choice {
        CpuNum cpu = INVALID_CPU_NUM;
        usize held = 0;
    };

    auto best = Choice{};
    if (candidates.test(from)) {
        best = Choice{from, Scheduler::of(from).num_runnable()};
        if (best.held == 0) {
            return from;
        }
    }

    // Fast idle lookup in the cache-sharing domain before walking wider levels.
    if (auto const *llc = Scheduler::of(from).llc_domain(); llc != nullptr) {
        auto const idle_llc = llc->span() & candidates & Scheduler::peek_idle_mask();
        CpuNum found = INVALID_CPU_NUM;
        idle_llc.for_each([&found](CpuNum const cpu) {
            if (found == INVALID_CPU_NUM && Scheduler::of(cpu).num_runnable() == 0) {
                found = cpu;
            }
        });
        if (found != INVALID_CPU_NUM) {
            return found;
        }
    }

    for (auto const *sd = Scheduler::of(from).sched_domain(); sd != nullptr; sd = sd->parent()) {
        auto least = Choice{};
        CpuNum idle_found = INVALID_CPU_NUM;
        for (auto const &group: sd->peer_groups()) {
            (group.span & candidates).for_each([&](CpuNum const cpu) {
                if (idle_found != INVALID_CPU_NUM) {
                    return;
                }
                auto const held = Scheduler::of(cpu).num_runnable();
                if (held == 0) {
                    idle_found = cpu;
                } else if (least.cpu == INVALID_CPU_NUM || held < least.held) {
                    least = Choice{cpu, held};
                }
            });
            if (idle_found != INVALID_CPU_NUM) {
                return idle_found;
            }
        }

        auto const margin = sd->has_flag(sched_domain::DomainFlags::Numa) ? usize{2} : usize{1};
        if (least.cpu != INVALID_CPU_NUM &&
            (best.cpu == INVALID_CPU_NUM || least.held + margin <= best.held)) {
            best = least;
        }
    }
    return best.cpu;
}

auto Scheduler::Balancer::idle_cpu_for(Thread &waiter, CpuNum const busy, CpuMask const &except)
    -> ustl::Option<CpuNum> {
    if (!StealPolicy::enabled()) {
        return ustl::none();
    }
    auto const idle = waiter.scheduler_state().cpu_affinity().get_available_mask(
        Scheduler::peek_idle_mask() & Scheduler::peek_active_mask());
    if (idle.none()) {
        return ustl::none();
    }
    auto const num_runnable = Scheduler::of(busy).num_runnable();
    for (auto const *sd = Scheduler::of(busy).sched_domain(); sd != nullptr; sd = sd->parent()) {
        if (num_runnable < StealPolicy::min_runnable(*sd)) {
            continue;
        }
        for (auto const &group: sd->peer_groups()) {
            ustl::Option<CpuNum> found;
            (group.span & idle).for_each([&](CpuNum const cpu) {
                if (!found && !except.test(cpu) && !Scheduler::of(cpu).num_runnable()) {
                    found = cpu;
                }
            });
            if (found) {
                return found;
            }
        }
    }
    return ustl::none();
}

auto Scheduler::Balancer::steal_work(CpuNum const thief, CpuMask const &victims) -> usize {
    auto &here = Scheduler::of(thief);
    if (!StealPolicy::enabled() || !here.is_state_active()) {
        return 0;
    }
    AutoPreemptDisabler const no_preemption;
    SCHEDULE_STEAL_LOOKS.add(thief, 1);
    StealTimer const timer{thief};

    auto const thief_load = here.load();
    auto const thief_is_idle = !(Weight{} < thief_load);
    auto const active = Scheduler::peek_active_mask();
    auto const eligible_peers = victims & active;

    for (auto const *sd = here.sched_domain(); sd != nullptr; sd = sd->parent()) {
        auto const min_runnable = StealPolicy::min_runnable(*sd);
        auto max_batch = StealPolicy::max_batch(*sd);
        if (max_batch > MAX_BATCH) {
            max_batch = MAX_BATCH;
        }

        // Domain mean covers thief and every active allowed CPU within sd->span().
        auto total = thief_load;
        usize cpus = 1;
        auto domain_others = sd->span() & eligible_peers;
        domain_others.set(thief, false);
        domain_others.for_each([&](CpuNum const cpu) {
            total += Scheduler::of(cpu).load();
            cpus += 1;
        });

        auto victim_cpu = INVALID_CPU_NUM;
        Weight busiest{};
        for (auto const &group: sd->peer_groups()) {
            (group.span & eligible_peers).for_each([&](CpuNum const cpu) {
                auto const &other = Scheduler::of(cpu);
                auto const load = other.load();
                if (other.num_runnable() >= min_runnable && busiest < load) {
                    busiest = load;
                    victim_cpu = cpu;
                }
            });
        }
        if (victim_cpu == INVALID_CPU_NUM) {
            continue;
        }

        Terms const terms{.thief_load = thief_load,
                          .thief_is_idle = thief_is_idle,
                          .mean = total / static_cast<i64>(cpus),
                          .min_runnable = min_runnable,
                          .max_batch = max_batch};
        auto const pulled = here.pull_queued(
            victim_cpu,
            [&terms](usize const num_runnable,
                     Weight const load) -> ustl::Option<Scheduler::PullBudget> {
                if (num_runnable < terms.min_runnable) {
                    return ustl::none();
                }
                auto const amount = pull_amount(terms.thief_load, load, terms.mean);
                auto const gap = terms.thief_load < load ? load - terms.thief_load : Weight{};
                return Scheduler::PullBudget{amount, terms.max_batch, terms.thief_is_idle, gap};
            });
        if (pulled) {
            SCHEDULE_STEALS.add(thief, static_cast<isize>(*pulled));
            return *pulled;
        }
    }
    return 0;
}

auto Scheduler::Balancer::num_steal_looks(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEAL_LOOKS.get(cpu));
}

auto Scheduler::Balancer::num_steals(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEALS.get(cpu));
}

auto Scheduler::Balancer::steal_nanoseconds(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEAL_NS.get(cpu));
}

auto Scheduler::Balancer::longest_steal_nanoseconds(CpuNum const cpu) -> u64 {
    return static_cast<u64>(SCHEDULE_STEAL_MAX_NS.get(cpu));
}
} // namespace ours::task
