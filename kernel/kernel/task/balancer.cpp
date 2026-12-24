/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/cpu.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/balancer.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <gktl/counter.hpp>

namespace ours::task {
namespace {
    GKTL_COUNTER(SCHEDULE_STEAL_LOOKS, "schedule.steal_looks");
    GKTL_COUNTER(SCHEDULE_STEALS, "schedule.steals");
    GKTL_COUNTER(SCHEDULE_STEAL_NS, "schedule.steal_ns");
    GKTL_COUNTER_DEFINE(SCHEDULE_STEAL_MAX_NS, "schedule.steal_max_ns", Max);

    /// Adds the time from its construction to its destruction to the counters of the time a look
    /// takes, on whichever way it leaves. The reading includes about one read of the steady clock.
    class StealTimer final {
      public:
        /// |cpu| is the CPU the time is counted for, which is not always the CPU that runs it.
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

    /// What a tier's look asks of its victim, read again under the victim's lock.
    struct Terms {
        Weight thief_load;
        bool thief_is_idle;
        /// The mean load of the CPUs looked at so far.
        Weight mean;
        usize min_runnable;
        usize max_batch;
    };
} // namespace

template <typename F>
auto Scheduler::Balancer::first_of_tiers(CpuMask const &among, F ask) const
    -> std::invoke_result_t<F &, sched_domain::TierKind, CpuMask const &> {
    for (auto const &domain: m_domains.view()) {
        if (auto answer = ask(domain.kind, domain.span & among)) {
            return answer;
        }
    }
    return ustl::none();
}

auto Scheduler::Balancer::balance_if_due() -> void {
    auto const period = StealPolicy::balance_period();
    auto const now = time::SteadyClock::now();
    if (period.count() == 0 || now < m_next_balance) {
        return;
    }
    // Set first: the look lets a preemption in as it ends, which comes back here.
    m_next_balance = now + period;
    auto _ = steal_work(Cpu::id(), Cpu::online_mask());
}

auto Scheduler::Balancer::select_target_cpu(Thread *thread) -> CpuNum {
    DEBUG_ASSERT(thread);

    auto &se = thread->scheduler_state();

    // Only ask a discipline that is implemented. "No discipline" and "the discipline has no
    // preference" want the same answer, and the fallback below already is that answer.
    auto target_cpu = INVALID_CPU_NUM;
    if (auto const schedule = se.schedule_if_any()) {
        target_cpu = schedule->select_target_cpu(thread, Cpu::online_mask());
    }
    if (target_cpu != INVALID_CPU_NUM) {
        return target_cpu;
    }

    // Where the thread's caches are warmest. One that never ran has no such CPU, and its memory was
    // written by whoever is placing it.
    auto const from = thread->is_state_initial() ? Cpu::id() : se.curr_cpu();
    auto &affinity = se.cpu_affinity();

    // The Active mask first: with_target_rq() selects again until it locks a scheduler that takes
    // the thread, so choosing an inactive CPU over and over could livelock it.
    target_cpu = pick_near(from, affinity.get_available_mask(Scheduler::peek_active_mask()));
    if (target_cpu != INVALID_CPU_NUM) {
        return target_cpu;
    }

    // Nothing is Active anywhere, which on the boot path is the ordinary state: task::init() builds
    // every CPU's idle thread before any CPU is set active. The tiers are not built yet either, and
    // |from| is the boot CPU.
    target_cpu = pick_near(from, affinity.get_available_mask(Cpu::online_mask()));
    DEBUG_ASSERT(target_cpu != INVALID_CPU_NUM, "no online CPU the thread may run on");
    return target_cpu;
}

auto Scheduler::Balancer::pick_near(CpuNum const from, CpuMask const &candidates) -> CpuNum {
    /// A CPU and the threads it was seen to hold.
    struct Choice {
        CpuNum cpu = INVALID_CPU_NUM;
        usize held = 0;
    };

    // Another CPU's count is read without its run queue lock: it is a hint that a move or a
    // re-selection may make stale a moment later anyway, and taking every remote lock to place one
    // thread would cost more than the occasional misplacement.
    auto best = Choice{};
    if (candidates.test(from)) {
        best = Choice{from, Scheduler::Current::get(from).num_runnable()};
        if (best.held == 0) {
            return from;
        }
    }

    auto const idle = Current::get(from).first_of_tiers(
        candidates,
        [&best](sched_domain::TierKind const kind, CpuMask const &tier) -> ustl::Option<CpuNum> {
            ustl::Option<CpuNum> found;
            auto least = Choice{};
            tier.for_each([&](CpuNum const cpu) {
                if (found) {
                    return;
                }
                // Read once: each read pulls in a cacheline its owner dirties on every enqueue
                // and dequeue.
                auto const held = Scheduler::Current::get(cpu).num_runnable();
                if (held == 0) {
                    found = cpu;
                } else if (least.cpu == INVALID_CPU_NUM || held < least.held) {
                    least = Choice{cpu, held};
                }
            });
            // A nearer CPU stays unless this tier's holds fewer: by one on the same node, and by
            // two on another, where the thread's memory stays behind.
            auto const margin = kind == sched_domain::TierKind::OtherNode ? usize{2} : usize{1};
            if (least.cpu != INVALID_CPU_NUM &&
                (best.cpu == INVALID_CPU_NUM || least.held + margin <= best.held)) {
                best = least;
            }
            return found;
        });
    if (idle) {
        return *idle;
    }
    return best.cpu;
}

auto Scheduler::Balancer::idle_cpu_for(Thread &waiter, CpuNum const busy, CpuMask const &except)
    -> ustl::Option<CpuNum> {
    if (!StealPolicy::enabled()) {
        return ustl::none();
    }
    // One word read is the whole cost on a machine with every CPU at work.
    auto const idle = waiter.scheduler_state().cpu_affinity().get_available_mask(
        Scheduler::peek_idle_mask() & Scheduler::peek_active_mask());
    if (idle.none()) {
        return ustl::none();
    }
    auto const num_runnable = Scheduler::Current::get(busy).num_runnable();
    return Current::get(busy).first_of_tiers(
        idle, [&](sched_domain::TierKind const kind, CpuMask const &tier) -> ustl::Option<CpuNum> {
            ustl::Option<CpuNum> found;
            if (num_runnable < StealPolicy::min_runnable(kind)) {
                return found;
            }
            tier.for_each([&](CpuNum const cpu) {
                // Idle and not yet given a thread: one placed there is about to run.
                if (!found && !except.test(cpu) && !Scheduler::Current::get(cpu).num_runnable()) {
                    found = cpu;
                }
            });
            return found;
        });
}

auto Scheduler::Balancer::steal_work(CpuNum const thief, CpuMask const &victims) -> usize {
    auto &here = Scheduler::Current::get(thief);
    // A CPU that is not active takes nothing: it is going offline, or has not started, and what it
    // took would wait on a queue nobody serves.
    if (!StealPolicy::enabled() || !here.is_state_active()) {
        return 0;
    }
    // Declared before the timer, so it is released after the timer has read the clock: a preemption
    // it lets in is not part of the look.
    AutoPreemptDisabler const no_preemption;
    SCHEDULE_STEAL_LOOKS.add(thief, 1);
    StealTimer const timer{thief};

    auto const thief_load = here.load();
    // Nothing queued and nothing running: the idle thread is not in the weight. Read once; a thread
    // that arrives meanwhile makes the answer stale, and a stale "idle" costs one thread taken that
    // did not strictly fit.
    auto const thief_is_idle = !(Weight{} < thief_load);

    // Each tier in turn, nearest first, until one gives a thread. The loads are hints, read without
    // the CPUs' locks. A tier lists every CPU that may ever exist, so it is cut to the ones active
    // now.
    auto total = thief_load;
    usize cpus = 1;
    auto const pulled = Current::get(thief).first_of_tiers(
        victims,
        [&](sched_domain::TierKind const kind, CpuMask const &tier) -> ustl::Option<usize> {
            // The policy is read once for the tier: a setting changed meanwhile is taken at the next
            // look.
            auto const min_runnable = StealPolicy::min_runnable(kind);
            auto max_batch = StealPolicy::max_batch(kind);
            if (max_batch > sched_domain::MAX_BATCH) {
                max_batch = sched_domain::MAX_BATCH;
            }
            auto victim_cpu = INVALID_CPU_NUM;
            Weight busiest{};
            (tier & Scheduler::peek_active_mask()).for_each([&](CpuNum const cpu) {
                auto const &other = Scheduler::Current::get(cpu);
                auto const load = other.load();
                total += load;
                cpus += 1;
                if (other.num_runnable() >= min_runnable && busiest < load) {
                    busiest = load;
                    victim_cpu = cpu;
                }
            });
            if (victim_cpu == INVALID_CPU_NUM) {
                return ustl::none();
            }

            Terms const terms{.thief_load = thief_load,
                              .thief_is_idle = thief_is_idle,
                              .mean = total / static_cast<i64>(cpus),
                              .min_runnable = min_runnable,
                              .max_batch = max_batch};
            return here.pull_queued(
                victim_cpu,
                [&terms](usize const num_runnable,
                         Weight const load) -> ustl::Option<Scheduler::PullBudget> {
                    // What chose the victim was read without its lock: another CPU may have taken from
                    // it since, so the count and the amount are asked again. The count is what
                    // guarantees a thread waiting behind the one it runs, and so that the amount may be
                    // none: a mean raised by load that cannot move does not send an idle CPU back to
                    // halt with that thread waiting.
                    if (num_runnable < terms.min_runnable) {
                        return ustl::none();
                    }
                    auto const amount =
                        sched_domain::pull_amount(terms.thief_load, load, terms.mean);
                    auto const gap = terms.thief_load < load ? load - terms.thief_load : Weight{};
                    return Scheduler::PullBudget{amount, terms.max_batch, terms.thief_is_idle, gap};
                });
        });
    if (!pulled) {
        return 0;
    }
    SCHEDULE_STEALS.add(thief, static_cast<isize>(*pulled));
    return *pulled;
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
