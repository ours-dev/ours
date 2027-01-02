/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/cpu.hpp>
#include <ours/task/deadline.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <span>

#include <kernel/kernel/task/sched/deadline_cbs.hpp>
#include <kernel/kernel/task/sched/discipline.hpp>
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
    auto find_idle_peer_for(Scheduler const &rq, usize const runnable, CpuAffinity const &affinity,
                            CpuMask const &except) -> CpuMask {
        if (!StealPolicy::enabled()) {
            return {};
        }
        auto const idle = affinity.get_available_mask(Scheduler::peek_idle_mask() &
                                                      Scheduler::peek_active_mask());
        if (idle.none()) {
            return {};
        }
        for (auto const *sd = rq.sched_domain(); sd != nullptr; sd = sd->parent()) {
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

/// Global non-throttling CBS/EDF scheduling and PI policy operating on each CPU's
/// `DeadlineRunQueue`.
class DeadlineDiscipline final: public Discipline {
  public:
    constexpr DeadlineDiscipline() : Discipline(true) {}

    auto enqueue_thread(Scheduler &rq, Thread &thread, EnqueueOptions const options) const
        -> void override {
        auto &dl_rq = deadline_rq(rq);
        dl_rq.m_canary.verify<DeadlineRunQueue>();

        auto &ctx = thread.scheduler_state();
        auto const &params = ctx.m_profile.effective.deadline;
        DEBUG_ASSERT(Utilization{0} < params.utilization,
                     "DeadlineDiscipline requires active DeadlineParams");

        rq.get_lock().assert_held();
        auto const at = rq_clock(rq);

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
            (&ctx == dl_rq.m_current) || (ctx.placement().state == Placement::State::Running);
        if (!is_running) {
            (void)dl_rq.m_queue.insert(ctx);
            dl_rq.m_num_queued += 1;
        } else {
            dl_rq.m_current = &ctx;
        }
        ctx.runqueue_state().on_enqueue();

        dl_rq.m_num_runnable.store(dl_rq.num_runnable() + 1, std::memory_order_relaxed);
        dl_rq.m_utilization.store(dl_rq.utilization() + params.utilization,
                                  std::memory_order_relaxed);
    }

    [[nodiscard]]
    auto dequeue_thread(Scheduler &rq, Thread &thread,
                        [[maybe_unused]] DequeueOptions const options) const -> bool override {
        auto &dl_rq = deadline_rq(rq);
        dl_rq.m_canary.verify<DeadlineRunQueue>();

        auto &ctx = thread.scheduler_state();
        if (&ctx != dl_rq.m_current) {
            DEBUG_ASSERT(dl_rq.m_num_queued > 0);
            (void)dl_rq.m_queue.erase(dl_rq.m_queue.iterator_to(ctx));
            dl_rq.m_num_queued -= 1;
        }
        ctx.runqueue_state().on_dequeue();

        auto const count = dl_rq.num_runnable();
        DEBUG_ASSERT(count > 0, "Dequeueing from empty DeadlineRunQueue on CPU[{}]", rq_cpu(rq));
        dl_rq.m_num_runnable.store(count - 1, std::memory_order_relaxed);
        dl_rq.m_utilization.store(dl_rq.utilization() -
                                      ctx.m_profile.effective.deadline.utilization,
                                  std::memory_order_relaxed);
        return true;
    }

    [[nodiscard]]
    auto pick_thread(Scheduler &rq, Thread &curr) const -> Thread * override {
        auto &dl_rq = deadline_rq(rq);
        dl_rq.m_canary.verify<DeadlineRunQueue>();
        if (dl_rq.num_runnable() == 0) [[likely]] {
            return nullptr;
        }

        auto &curr_ctx = curr.scheduler_state();
        auto const curr_active =
            (&curr_ctx == dl_rq.m_current) && curr_ctx.runqueue_state().is_active();
        if (dl_rq.m_queue.empty()) {
            return curr_active ? &curr : nullptr;
        }

        auto &earliest = *dl_rq.m_queue.begin();
        if (curr_active && curr_ctx.m_deadline.finish_time <= earliest.m_deadline.finish_time) {
            return &curr;
        }
        return Thread::of(&earliest);
    }

    auto put_prev_thread(Scheduler &rq, Thread &prev) const -> void override {
        auto &dl_rq = deadline_rq(rq);
        dl_rq.m_canary.verify<DeadlineRunQueue>();

        dl_rq.m_current = nullptr;
        auto &ctx = prev.scheduler_state();
        if (ctx.runqueue_state().is_active()) {
            (void)dl_rq.m_queue.insert(ctx);
            dl_rq.m_num_queued += 1;
        }
    }

    auto set_next_thread(Scheduler &rq, Thread &next) const -> void override {
        auto &dl_rq = deadline_rq(rq);
        dl_rq.m_canary.verify<DeadlineRunQueue>();

        auto &ctx = next.scheduler_state();
        if (ctx.runqueue_state().is_active()) {
            DEBUG_ASSERT(dl_rq.m_num_queued > 0);
            (void)dl_rq.m_queue.erase(dl_rq.m_queue.iterator_to(ctx));
            dl_rq.m_num_queued -= 1;
        }
        dl_rq.m_current = &ctx;
    }

    [[nodiscard]]
    auto update_thread(Scheduler &rq, Thread &curr, SchedDuration const elapsed) const
        -> bool override {
        deadline_rq(rq).m_canary.verify<DeadlineRunQueue>();

        auto &ctx = curr.scheduler_state();
        if (elapsed > SchedDuration{0}) {
            ctx.m_deadline.time_slice_ns -= elapsed;
        }
        return advance_exhausted(ctx.m_deadline, ctx.m_profile.effective.deadline);
    }

    [[nodiscard]]
    auto next_event(Scheduler &rq, SchedTime const at) const -> ustl::Option<SchedTime> override {
        auto &dl_rq = deadline_rq(rq);
        dl_rq.m_canary.verify<DeadlineRunQueue>();

        if (dl_rq.m_current == nullptr) {
            return ustl::none();
        }
        return ustl::Option<SchedTime>(
            at + std::max(dl_rq.m_current->m_deadline.time_slice_ns, SchedDuration{0}));
    }

    auto yield_thread(Scheduler &rq, Thread &curr, Thread *const target) const -> bool override {
        deadline_rq(rq).m_canary.verify<DeadlineRunQueue>();
        if (target != nullptr) {
            return false;
        }

        rq.get_lock().assert_held();
        auto &ctx = curr.scheduler_state();
        auto &dl = ctx.m_deadline;
        if (rq_clock(rq) < dl.start_time) {
            return true;
        }
        auto const &params = ctx.m_profile.effective.deadline;
        dl.start_time = dl.finish_time;
        dl.finish_time = dl.start_time + params.deadline;
        dl.time_slice_ns = params.capacity;
        return true;
    }

    [[nodiscard]]
    auto should_preempt_thread([[maybe_unused]] Scheduler &rq, Thread &curr, Thread &target,
                               PreemptReason const &reason) const -> bool override {
        if (reason.kind != PreemptReason::Kind::Unpark && &target == &curr) {
            return true;
        }
        return target.scheduler_state().m_deadline.finish_time <
               curr.scheduler_state().m_deadline.finish_time;
    }

    auto switched_from(Scheduler &rq, Thread &target) const -> void override {
        auto &dl_rq = deadline_rq(rq);
        if (&target.scheduler_state() == dl_rq.m_current) {
            dl_rq.m_current = nullptr;
        }
    }

    [[nodiscard]]
    auto select_thread_cpu(Thread &thread, CpuNum const prev_cpu, UnparkOptions const options) const
        -> CpuNum override {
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
                auto const &peer = Scheduler::of(cpu);
                auto const util = deadline_rq(peer).utilization();
                return Choice{
                    .cpu = cpu,
                    .util = util,
                    .total_runnable = peer.num_runnable(),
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

    [[nodiscard]]
    auto find_idle_peer(Scheduler &rq, Thread const &waiter, CpuMask const &exclude) const
        -> CpuMask override {
        auto &dl_rq = deadline_rq(rq);
        dl_rq.m_canary.verify<DeadlineRunQueue>();
        auto const runnable = dl_rq.num_runnable();
        if (auto const kicked =
                find_idle_peer_for(rq, runnable, waiter.scheduler_state().cpu_affinity(), exclude);
            kicked.any()) {
            return kicked;
        }

        usize scanned = 0;
        for (auto const &ctx: dl_rq.m_queue) {
            scanned += 1;
            if (!ctx.on_cpu()) {
                if (auto const kicked =
                        find_idle_peer_for(rq, runnable, ctx.cpu_affinity(), exclude);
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

    [[nodiscard]]
    auto balance(Scheduler &rq, BalanceMode const mode, Puller &puller) const -> usize override {
        if (!StealPolicy::enabled()) {
            return 0;
        }
        auto &dl_rq = deadline_rq(rq);
        if (mode == BalanceMode::Periodic) {
            auto const period = StealPolicy::balance_period();
            if (period.count() == 0) {
                return 0;
            }
            auto const at = time::SteadyClock::now();
            if (at < dl_rq.m_next_balance) {
                return 0;
            }
            dl_rq.m_next_balance = at + period;
        }

        puller.note_look();

        auto const thief = puller.thief_cpu();
        auto const thief_util = dl_rq.utilization();
        auto const thief_is_idle = !(Utilization{} < thief_util) && (rq.num_runnable() == 0);
        auto const eligible_peers = puller.allowed_victims() & Scheduler::peek_active_mask();

        for (auto const *sd = rq.sched_domain(); sd != nullptr; sd = sd->parent()) {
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
                total += deadline_rq(Scheduler::of(cpu)).utilization();
                cpus += 1;
            });

            auto victim_cpu = INVALID_CPU_NUM;
            Utilization busiest{};
            for (auto const &group: sd->peer_groups()) {
                (group.span & eligible_peers).for_each([&](CpuNum const cpu) {
                    auto const &peer = deadline_rq(Scheduler::of(cpu));
                    auto const peer_util = peer.utilization();
                    if (peer.num_runnable() >= min_runnable && busiest < peer_util) {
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
                [&terms](Scheduler &victim_rq, Puller::IsMovableFn const is_movable,
                         std::span<Thread *> const out_batch) -> usize {
                    auto &victim_dl = deadline_rq(victim_rq);
                    if (victim_dl.num_runnable() < terms.min_runnable) {
                        return 0;
                    }
                    auto const victim_util = victim_dl.utilization();
                    auto const amount = pull_amount(terms.thief_util, victim_util, terms.mean);
                    auto const gap = terms.thief_util < victim_util ? victim_util - terms.thief_util
                                                                    : Utilization{};
                    PullBudget<Utilization> budget{amount, terms.max_batch, terms.thief_is_idle,
                                                   gap};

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

    auto for_each_waiting(Scheduler &rq,
                          ustl::function::FunctionRef<bool(Thread &)> const visit) const
        -> void override {
        for (auto &ctx: deadline_rq(rq).m_queue) {
            if (!visit(*Thread::of(&ctx))) {
                return;
            }
        }
    }

    auto update_thread_pi(Thread &target, PiUpdate const &update) const -> void override {
        auto &ctx = state_of(target);
        auto &dl = deadline_of(ctx);
        auto const &new_ep = effective_of(ctx);
        bool const is_sink = !target.waiter_state().is_queued_owned();

        switch (update.kind) {
            case PiUpdate::Kind::BaseChanged:
                cbs_base_changed(dl, update.old_ep, new_ep, update.at, update.was_active, is_sink);
                return;

            case PiUpdate::Kind::UpstreamChanged: {
                DEBUG_ASSERT(update.upstream != nullptr);
                auto const &up_ctx = state_of(*update.upstream);
                auto const &up_dl = deadline_of(up_ctx);
                auto const up_finish =
                    effective_of(up_ctx).discipline == DisciplineKind::Deadline &&
                            up_dl.finish_time > SchedTime{0}
                        ? up_dl.finish_time
                        : SchedTime::max();
                cbs_upstream_changed(dl, update.old_ep, new_ep, update.at, update.was_active,
                                     is_sink, up_finish);
                return;
            }

            case PiUpdate::Kind::Joined: {
                auto up_snap = SinkSnapshot{.lag = SchedDuration{0}, .finish = update.hint_finish};
                if (update.upstream != nullptr) {
                    auto const &up_ctx = state_of(*update.upstream);
                    up_snap = read_thread_cbs(deadline_of(up_ctx), effective_of(up_ctx), update.at,
                                              is_active(up_ctx));
                }
                cbs_edge_joined(dl, update.old_ep, new_ep, update.at, update.was_active, is_sink,
                                up_snap);
                return;
            }

            case PiUpdate::Kind::Split: {
                DeadlineDynamicState *up_dl = nullptr;
                EffectiveProfile const *up_ep = nullptr;
                if (update.split_upstream != nullptr) {
                    auto &up_ctx = state_of(*update.split_upstream);
                    up_dl = &deadline_of(up_ctx);
                    up_ep = &effective_of(up_ctx);
                }
                cbs_edge_split(dl, update.old_ep, new_ep, update.at, update.was_active, is_sink,
                               up_dl, up_ep);
                return;
            }
        }
    }
};

namespace {
    constexpr DeadlineDiscipline DEADLINE_DISCIPLINE{};
} // namespace

auto deadline_discipline() -> Discipline const & {
    return DEADLINE_DISCIPLINE;
}

} // namespace ours::task::sched
