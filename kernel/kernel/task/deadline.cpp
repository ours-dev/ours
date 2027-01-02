/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/cpu.hpp>
#include <ours/task/deadline.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <span>

#include <sched_balance/steal_budget.hpp>
#include <sched_domain/sched_domain.hpp>

namespace ours::task::sched {
namespace {
    struct DeadlineBalanceTerms {
        Utilization thief_util;
        bool thief_is_idle;
        Utilization mean;
        usize min_runnable;
        usize max_batch;
    };

    /// Rolls an exhausted slice forward across whole periods of |params| without throttling.
    [[nodiscard]]
    constexpr auto advance_exhausted(DeadlineDynamicState &dl, DeadlineParams const &params)
        -> bool {
        if (dl.time_slice_ns > SchedDuration{0}) {
            return false;
        }
        auto const periods = (-dl.time_slice_ns).raw() / params.capacity.raw() + 1;
        dl.start_time = dl.finish_time + params.deadline * (periods - 1);
        dl.finish_time = dl.start_time + params.deadline;
        dl.time_slice_ns += params.capacity * periods;
        return true;
    }

    /// Picks the closest active idle peer CPU allowed by |affinity| and not in |except|.
    [[nodiscard]]
    auto find_idle_peer(CpuNum const here_cpu, usize const runnable, CpuAffinity const &affinity,
                        CpuMask const &except) -> CpuMask {
        if (!StealPolicy::enabled()) {
            return {};
        }
        auto const idle = affinity.get_available_mask(Scheduler::peek_idle_mask() &
                                                      Scheduler::peek_active_mask());
        if (idle.none()) {
            return {};
        }
        for (auto const *sd = Scheduler::of(here_cpu).sched_domain(); sd != nullptr;
             sd = sd->parent()) {
            if (runnable < StealPolicy::min_runnable(*sd)) {
                continue;
            }
            for (auto const &group: sd->peer_groups()) {
                CpuNum found = INVALID_CPU_NUM;
                (group.span & idle).for_each([&](CpuNum const cpu) {
                    if (found == INVALID_CPU_NUM && !except.test(cpu) &&
                        Scheduler::of(cpu).num_runnable() == 0) {
                        found = cpu;
                    }
                });
                if (found != INVALID_CPU_NUM) {
                    return CpuMask::of(found);
                }
            }
        }
        return {};
    }
} // namespace

auto DeadlineScheduler::enqueue_thread(Thread &thread, EnqueueOptions const options) -> void {
    m_canary.verify<Self>();

    auto &ctx = thread.scheduler_state();
    auto const &params = ctx.m_profile.effective.deadline;
    DEBUG_ASSERT(Utilization{0} < params.utilization,
                 "DeadlineScheduler requires active DeadlineParams");

    auto &sched = Scheduler::of(m_cpu);
    sched.get_lock().assert_held();
    auto const at = sched.m_clock;

    auto const reset_period = [&] {
        ctx.m_deadline.start_time = at;
        ctx.m_deadline.finish_time = at + params.deadline;
        ctx.m_deadline.time_slice_ns = params.capacity;
    };

    if (!!(options & EnqueueOptions::Restore)) {
        if (ctx.m_deadline.time_slice_ns <= SchedDuration{0}) {
            if (ctx.m_deadline.finish_time == SchedTime{0}) {
                reset_period();
            } else {
                (void)advance_exhausted(ctx.m_deadline, params);
            }
        }
    } else if (!!(options & EnqueueOptions::Migrated) && !(options & EnqueueOptions::WakeUp)) {
        if (ctx.m_deadline.time_slice_ns <= SchedDuration{0}) {
            (void)advance_exhausted(ctx.m_deadline, params);
        }
    } else if (ctx.m_deadline.time_slice_ns <= SchedDuration{0} ||
               at >= ctx.m_deadline.finish_time ||
               ctx.m_deadline.time_slice_ns >
                   (ctx.m_deadline.finish_time - at) * params.utilization) {
        reset_period();
    }

    auto const is_running =
        (&ctx == m_current) || (ctx.placement().state == Placement::State::Running);
    if (!is_running) {
        (void)m_queue.insert(ctx);
        m_num_queued += 1;
    } else {
        m_current = &ctx;
    }
    ctx.runqueue_state().on_enqueue();

    m_num_runnable.store(m_num_runnable.load(std::memory_order_relaxed) + 1,
                         std::memory_order_relaxed);
    m_utilization.store(m_utilization.load(std::memory_order_relaxed) + params.utilization,
                        std::memory_order_relaxed);
}

auto DeadlineScheduler::dequeue_thread(Thread &thread,
                                       [[maybe_unused]] DequeueOptions const options) -> bool {
    m_canary.verify<Self>();

    auto &ctx = thread.scheduler_state();
    if (&ctx != m_current) {
        DEBUG_ASSERT(m_num_queued > 0);
        (void)m_queue.erase(m_queue.iterator_to(ctx));
        m_num_queued -= 1;
    }
    ctx.runqueue_state().on_dequeue();

    auto const count = m_num_runnable.load(std::memory_order_relaxed);
    DEBUG_ASSERT(count > 0, "Dequeueing from empty DeadlineScheduler on CPU[{}]", m_cpu);
    m_num_runnable.store(count - 1, std::memory_order_relaxed);
    m_utilization.store(m_utilization.load(std::memory_order_relaxed) -
                            ctx.m_profile.effective.deadline.utilization,
                        std::memory_order_relaxed);
    return true;
}

auto DeadlineScheduler::update_thread(Thread &curr, SchedDuration const elapsed) -> bool {
    m_canary.verify<Self>();

    auto &ctx = curr.scheduler_state();
    if (elapsed > SchedDuration{0}) {
        ctx.m_deadline.time_slice_ns -= elapsed;
    }
    return advance_exhausted(ctx.m_deadline, ctx.m_profile.effective.deadline);
}

auto DeadlineScheduler::yield_thread(Thread &curr) -> void {
    m_canary.verify<Self>();

    auto &sched = Scheduler::of(m_cpu);
    sched.get_lock().assert_held();
    auto &ctx = curr.scheduler_state();
    auto &dl = ctx.m_deadline;
    if (sched.m_clock < dl.start_time) {
        return;
    }
    auto const &params = ctx.m_profile.effective.deadline;
    dl.start_time = dl.finish_time;
    dl.finish_time = dl.start_time + params.deadline;
    dl.time_slice_ns = params.capacity;
}

auto DeadlineScheduler::pick_thread(Thread &curr) -> Thread * {
    m_canary.verify<Self>();
    if (m_num_runnable.load(std::memory_order_relaxed) == 0) [[likely]] {
        return nullptr;
    }

    auto &curr_ctx = curr.scheduler_state();
    auto const curr_active = (&curr_ctx == m_current) && curr_ctx.runqueue_state().is_active();
    if (m_queue.empty()) {
        return curr_active ? &curr : nullptr;
    }

    auto &earliest = *m_queue.begin();
    if (curr_active && curr_ctx.m_deadline.finish_time <= earliest.m_deadline.finish_time) {
        return &curr;
    }
    return Thread::of(&earliest);
}

auto DeadlineScheduler::put_prev_thread(Thread &prev) -> void {
    m_canary.verify<Self>();

    m_current = nullptr;
    auto &ctx = prev.scheduler_state();
    if (ctx.runqueue_state().is_active()) {
        (void)m_queue.insert(ctx);
        m_num_queued += 1;
    }
}

auto DeadlineScheduler::set_next_thread(Thread &next) -> void {
    m_canary.verify<Self>();

    auto &ctx = next.scheduler_state();
    if (ctx.runqueue_state().is_active()) {
        DEBUG_ASSERT(m_num_queued > 0);
        (void)m_queue.erase(m_queue.iterator_to(ctx));
        m_num_queued -= 1;
    }
    m_current = &ctx;
}

auto DeadlineScheduler::next_event(SchedTime const at) -> ustl::Option<SchedTime> {
    m_canary.verify<Self>();

    if (m_current == nullptr) {
        return ustl::none();
    }
    return ustl::Option<SchedTime>(at +
                                   std::max(m_current->m_deadline.time_slice_ns, SchedDuration{0}));
}

auto DeadlineScheduler::unpark_preempt(Thread &curr, Thread &thread) -> bool {
    return thread.scheduler_state().m_deadline.finish_time <
           curr.scheduler_state().m_deadline.finish_time;
}

auto DeadlineScheduler::profile_changed(Thread &curr, Thread &target,
                                        [[maybe_unused]] EffectiveProfile const &old_ep) -> bool {
    if (&target == &curr) {
        return true;
    }
    return target.scheduler_state().m_deadline.finish_time <
           curr.scheduler_state().m_deadline.finish_time;
}

auto DeadlineScheduler::switched_from(Thread &target) -> void {
    if (&target.scheduler_state() == m_current) {
        m_current = nullptr;
    }
}

auto DeadlineScheduler::switched_to(Thread &curr, Thread &target) -> bool {
    if (&target == &curr) {
        return true;
    }
    return target.scheduler_state().m_deadline.finish_time <
           curr.scheduler_state().m_deadline.finish_time;
}

auto DeadlineScheduler::on_thread_unpark(Thread &curr, Thread &thread, bool const preempted,
                                         CpuMask const &pending) -> CpuMask {
    m_canary.verify<Self>();
    auto const runnable = m_num_runnable.load(std::memory_order_relaxed);
    auto const &primary = (preempted && !curr.is_idle_thread() &&
                           curr.scheduler_state().discipline() == DisciplineKind::Deadline)
                              ? curr
                              : thread;
    if (auto const kicked =
            find_idle_peer(m_cpu, runnable, primary.scheduler_state().cpu_affinity(), pending);
        kicked.any()) {
        return kicked;
    }

    usize scanned = 0;
    for (auto const &ctx: m_queue) {
        scanned += 1;
        if (!ctx.on_cpu()) {
            if (auto const kicked = find_idle_peer(m_cpu, runnable, ctx.cpu_affinity(), pending);
                kicked.any()) {
                return kicked;
            }
        }
        if (scanned >= MAX_BATCH) {
            break;
        }
    }
    return {};
}

auto DeadlineScheduler::on_thread_affinity_changed(Thread &thread) -> CpuMask {
    return find_idle_peer(m_cpu, m_num_runnable.load(std::memory_order_relaxed),
                          thread.scheduler_state().cpu_affinity(), {});
}

auto DeadlineScheduler::select_thread_cpu(Thread &thread, CpuNum const prev_cpu,
                                          UnparkOptions const options) -> CpuNum {
    if (!!(options & UnparkOptions::ThisCpu)) {
        return mm::CpuLocal::current_cpu();
    }

    auto const &ctx = thread.scheduler_state();
    auto const needed = ctx.m_profile.effective.deadline.utilization;
    auto const &affinity = ctx.cpu_affinity();

    auto const pick_near = [needed](CpuNum const from, CpuMask const &candidates) -> CpuNum {
        if (candidates.none()) {
            return INVALID_CPU_NUM;
        }

        struct Choice {
            CpuNum cpu = INVALID_CPU_NUM;
            Utilization util{};
            usize total_runnable = 0;
            bool fits = false;
        };

        auto const evaluate_cpu = [needed](CpuNum const cpu) -> Choice {
            DEBUG_ASSERT(cpu < MAX_CPU && INSTANCES[cpu] != nullptr);
            auto const util = INSTANCES[cpu]->m_utilization.load(std::memory_order_relaxed);
            return Choice{
                .cpu = cpu,
                .util = util,
                .total_runnable = Scheduler::of(cpu).num_runnable(),
                .fits = (util + needed <= MAX_DEADLINE_UTILIZATION),
            };
        };

        auto const prefers = [](Choice const &challenger, Choice const &incumbent) -> bool {
            if (incumbent.cpu == INVALID_CPU_NUM) {
                return true;
            }
            if (challenger.fits != incumbent.fits) {
                return challenger.fits;
            }
            if (challenger.util != incumbent.util) {
                return challenger.util < incumbent.util;
            }
            return challenger.total_runnable < incumbent.total_runnable;
        };

        auto best = Choice{};
        if (candidates.test(from)) {
            best = evaluate_cpu(from);
            if (best.total_runnable == 0) {
                return from;
            }
        }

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

        for (auto const *sd = Scheduler::of(from).sched_domain(); sd != nullptr;
             sd = sd->parent()) {
            CpuNum idle_found = INVALID_CPU_NUM;
            for (auto const &group: sd->peer_groups()) {
                (group.span & candidates).for_each([&](CpuNum const cpu) {
                    if (idle_found != INVALID_CPU_NUM) {
                        return;
                    }
                    auto const candidate = evaluate_cpu(cpu);
                    if (candidate.total_runnable == 0) {
                        idle_found = cpu;
                        return;
                    }
                    if (prefers(candidate, best)) {
                        best = candidate;
                    }
                });
                if (idle_found != INVALID_CPU_NUM) {
                    return idle_found;
                }
            }
        }

        if (best.cpu == INVALID_CPU_NUM) {
            candidates.for_each([&](CpuNum const cpu) {
                auto const candidate = evaluate_cpu(cpu);
                if (prefers(candidate, best)) {
                    best = candidate;
                }
            });
        }
        return best.cpu;
    };

    auto target_cpu =
        pick_near(prev_cpu, affinity.get_available_mask(Scheduler::peek_active_mask()));
    if (target_cpu != INVALID_CPU_NUM) {
        return target_cpu;
    }

    target_cpu = pick_near(prev_cpu, affinity.get_available_mask(Cpu::online_mask()));
    DEBUG_ASSERT(target_cpu != INVALID_CPU_NUM, "no online CPU the thread may run on");
    return target_cpu;
}

auto DeadlineScheduler::balance(BalanceMode const mode, Puller &puller) -> usize {
    if (!StealPolicy::enabled()) {
        return 0;
    }
    if (mode == BalanceMode::Periodic) {
        auto const period = StealPolicy::balance_period();
        if (period.count() == 0) {
            return 0;
        }
        auto const at = time::SteadyClock::now();
        if (at < m_next_balance) {
            return 0;
        }
        m_next_balance = at + period;
    }

    puller.note_look();

    auto const peer_of = [](CpuNum const cpu) -> DeadlineScheduler const & {
        DEBUG_ASSERT(cpu < MAX_CPU && INSTANCES[cpu] != nullptr);
        return *INSTANCES[cpu];
    };

    auto const thief = puller.thief_cpu();
    auto const &here = Scheduler::of(thief);
    auto const thief_util = m_utilization.load(std::memory_order_relaxed);
    auto const thief_is_idle = !(Utilization{} < thief_util) && (here.num_runnable() == 0);
    auto const eligible_peers = puller.allowed_victims() & Scheduler::peek_active_mask();

    for (auto const *sd = here.sched_domain(); sd != nullptr; sd = sd->parent()) {
        auto const min_runnable = StealPolicy::min_runnable(*sd);
        auto max_batch = StealPolicy::max_batch(*sd);
        if (max_batch > MAX_BATCH) {
            max_batch = MAX_BATCH;
        }

        auto total = thief_util;
        usize cpus = 1;
        auto domain_others = sd->span() & eligible_peers;
        domain_others.set(thief, false);
        domain_others.for_each([&](CpuNum const cpu) {
            total += peer_of(cpu).m_utilization.load(std::memory_order_relaxed);
            cpus += 1;
        });

        auto victim_cpu = INVALID_CPU_NUM;
        Utilization busiest{};
        for (auto const &group: sd->peer_groups()) {
            (group.span & eligible_peers).for_each([&](CpuNum const cpu) {
                auto const &peer = peer_of(cpu);
                auto const peer_util = peer.m_utilization.load(std::memory_order_relaxed);
                if (peer.m_num_runnable.load(std::memory_order_relaxed) >= min_runnable &&
                    busiest < peer_util) {
                    busiest = peer_util;
                    victim_cpu = cpu;
                }
            });
        }
        if (victim_cpu == INVALID_CPU_NUM) {
            continue;
        }

        DeadlineBalanceTerms const terms{.thief_util = thief_util,
                                         .thief_is_idle = thief_is_idle,
                                         .mean = total / static_cast<i64>(cpus),
                                         .min_runnable = min_runnable,
                                         .max_batch = max_batch};
        auto const pulled = puller.pull_from(
            victim_cpu,
            [&terms](ISchedule &victim_schedule, Puller::IsMovableFn const &is_movable,
                     std::span<Thread *> const out_batch) -> usize {
                auto &victim_dl = static_cast<DeadlineScheduler &>(victim_schedule);
                if (victim_dl.m_num_runnable.load(std::memory_order_relaxed) < terms.min_runnable) {
                    return 0;
                }
                auto const victim_util = victim_dl.m_utilization.load(std::memory_order_relaxed);
                auto const amount = pull_amount(terms.thief_util, victim_util, terms.mean);
                auto const gap =
                    terms.thief_util < victim_util ? victim_util - terms.thief_util : Utilization{};
                PullBudget<Utilization> budget{amount, terms.max_batch, terms.thief_is_idle, gap};

                usize count = 0;
                usize scanned = 0;
                for (auto &ctx: victim_dl.m_queue) {
                    scanned += 1;
                    auto *const queued = Thread::of(&ctx);
                    if (is_movable(*queued) &&
                        budget.offer(ctx.m_profile.effective.deadline.utilization)) {
                        out_batch[count] = queued;
                        count += 1;
                    }
                    if (scanned >= MAX_SCAN || count >= out_batch.size() || budget.done()) {
                        break;
                    }
                }
                return count;
            });
        if (pulled) {
            return *pulled;
        }
    }
    return 0;
}

auto DeadlineScheduler::for_each_waiting(ustl::function::Function<bool(Thread &)> const &visit)
    -> void {
    for (auto &ctx: m_queue) {
        if (!visit(*Thread::of(&ctx))) {
            return;
        }
    }
}

} // namespace ours::task::sched
