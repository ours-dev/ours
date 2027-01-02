/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/cpu.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
#include <span>
#include <utility>

#include <kernel/kernel/task/sched/discipline.hpp>
#include <sched_balance/steal_budget.hpp>
#include <sched_domain/sched_domain.hpp>
#include <ustl/collections/intrusive/set.hpp>

namespace ours::task::sched {
namespace {
    struct BalanceTerms {
        Weight thief_load;
        bool thief_is_idle;
        Weight mean;
        usize min_runnable;
        usize max_batch;
    };

    /// How many of its own requests a thread may be owed, or owe, when placed.
    constexpr i64 MAX_LAG_REQUESTS = 2;
} // namespace

auto FairRunQueue::dequeue_object(SchedulerState &object) -> void {
    (void)queue_.erase(queue_.iterator_to(object));

    weight_sum_ -= object.weight();
    total_vruntime_ -= term_of(object);
}

auto FairRunQueue::enqueue_object(SchedulerState &object) -> void {
    (void)queue_.insert(object);

    weight_sum_ += object.weight();
    total_vruntime_ += term_of(object);
}

// RelativeWeightedOwnedVirtualTime(i) = Weight(i) * (OwnedVirtualTime(i) - ZeroVirtualTime);
// RelativeWeightedOwnedVirtualTimeSum = \Sum RelativeWeightedOwnedVirtualTime(i)
// WeightedOwnedVirtualTimeSum = RelativeWeightedOwnedVirtualTimeSum + ZeroVirtualTime * TotalWeight
//
// The sum here is the tree's alone, so it shifts by the tree's weight. The running thread's term
// is computed on demand by sums() from its vruntime against the active zero.
auto FairRunQueue::update_zero_vruntime(SchedDuration const delta) -> void {
    total_vruntime_ -= weighted_offset(delta, weight_sum_);
    zero_vruntime_ += delta;
}

auto FairRunQueue::recenter() -> void {
    auto const terms = sums();
    if (terms.weight == Weight{0}) {
        return;
    }

    update_zero_vruntime(weighted_mean_offset(terms.total, terms.weight));
}

auto FairRunQueue::avg_vruntime() -> SchedDuration {
    recenter();
    return zero_vruntime_;
}

/// Global EEVDF scheduling policy operating on each CPU's `FairRunQueue`.
class FairDiscipline final: public Discipline {
  public:
    constexpr FairDiscipline() : Discipline(false) {}

    auto enqueue_thread(Scheduler &rq, Thread &thread, EnqueueOptions const options) const
        -> void override {
        auto &queue = fair_rq(rq);
        queue.verify();

        auto &ctx = thread.scheduler_state();
        adjust_vlag(queue, ctx, options);
        if (!!(options & EnqueueOptions::WakeUp)) {
            ctx.m_fair.is_awaiting_first_run = true;
        }

        auto const is_running =
            (&ctx == queue.current()) || (ctx.placement().state == Placement::State::Running);
        if (!is_running) {
            queue.enqueue_object(ctx);
            queue.inc_queued();
            ctx.runqueue_state().on_enqueue();
            collect_debt(queue);
        } else {
            queue.set_current(ctx);
            ctx.runqueue_state().on_enqueue();
        }

        queue.m_num_runnable.store(queue.num_runnable() + 1, std::memory_order_relaxed);
        queue.m_load.store(queue.load() + ctx.weight(), std::memory_order_relaxed);
    }

    [[nodiscard]]
    auto dequeue_thread(Scheduler &rq, Thread &thread, DequeueOptions const options) const
        -> bool override {
        auto &queue = fair_rq(rq);
        queue.verify();

        auto &ctx = thread.scheduler_state();
        if constexpr (SCHED_DELAY_DEQUEUE) {
            if (try_to_delay_dequeue(queue, ctx, options)) {
                return false;
            }
        }

        auto const is_current_thread = (&ctx == queue.current());
        update_vlag(queue, ctx);
        if (!is_current_thread) {
            queue.dequeue_object(ctx);
            queue.dec_queued();
        }
        ctx.runqueue_state().on_dequeue();

        // A Save/Restore pair re-keys the nominee in place; any genuine departure drops the
        // nomination.
        if (&thread == queue.m_nominated && !(options & DequeueOptions::Save)) {
            queue.m_nominated = nullptr;
        }

        auto const count = queue.num_runnable();
        DEBUG_ASSERT(count > 0, "Dequeueing from empty FairRunQueue on CPU[{}]", rq_cpu(rq));
        queue.m_num_runnable.store(count - 1, std::memory_order_relaxed);
        queue.m_load.store(queue.load() - ctx.weight(), std::memory_order_relaxed);

        return true;
    }

    [[nodiscard]]
    auto pick_thread(Scheduler &rq, Thread &curr) const -> Thread * override {
        auto &queue = fair_rq(rq);
        Thread *next = queue.m_nominated;
        if (next != nullptr) [[unlikely]] {
            // Clear only when set so ordinary reschedules avoid dirtying the slot.
            queue.m_nominated = nullptr;
        } else {
            next = evaluate_next_thread(queue, curr);
        }
        queue.m_had_cpu = (next == &curr);
        return next;
    }

    auto put_prev_thread(Scheduler &rq, Thread &prev) const -> void override {
        auto &queue = fair_rq(rq);
        queue.verify();

        queue.clear_current();
        auto &ctx = prev.scheduler_state();
        if (ctx.runqueue_state().is_active()) {
            queue.enqueue_object(ctx);
        }
    }

    auto set_next_thread(Scheduler &rq, Thread &next) const -> void override {
        auto &queue = fair_rq(rq);
        queue.verify();

        auto &ctx = next.scheduler_state();
        if (ctx.runqueue_state().is_active()) {
            queue.dequeue_object(ctx);
        }
        queue.set_current(ctx);
        ctx.m_fair.is_awaiting_first_run = false;
        ctx.m_fair.has_yielded = false;
    }

    [[nodiscard]]
    auto update_thread(Scheduler &rq, Thread &curr, SchedDuration const elapsed) const
        -> bool override {
        auto &queue = fair_rq(rq);
        queue.verify();

        auto &ctx = curr.scheduler_state();
        if (elapsed > SchedDuration{0}) {
            ctx.m_fair.vruntime += elapsed / ctx.weight();
        }

        // Compare on the virtual clock: vdeadline is vruntime plus at least one request, so any
        // starting offset cancels once one request of weighted time has elapsed.
        if (ctx.m_fair.vruntime >= ctx.virtual_deadline()) {
            start_request(ctx);

            // A thread that is only ever re-picked reaches no placement or lag, and its offset from
            // zero would otherwise grow with its clock until it saturates.
            queue.recenter();
            return true;
        }
        return false;
    }

    [[nodiscard]]
    auto next_event(Scheduler &rq, SchedTime const at) const -> ustl::Option<SchedTime> override {
        auto &queue = fair_rq(rq);
        queue.verify();

        auto const *const curr = queue.current();
        if (curr == nullptr) {
            return ustl::none();
        }

        auto left = (curr->m_fair.vdeadline - curr->m_fair.vruntime).mul_ceil(curr->weight());
        if (queue.empty()) {
            return ustl::Option<SchedTime>(at + left);
        }

        auto const had_the_cpu = queue.m_had_cpu;
        auto const terms = queue.sums();

        // Among waiters that can cut |curr|'s slice short, track the earliest to become eligible
        // both with an earlier deadline (preempts as soon as eligible) and with a later deadline
        // (preempts once both eligible and |curr| becomes ineligible).
        SchedulerState const *earlier = nullptr;
        SchedulerState const *later = nullptr;
        auto const first_of = [](SchedulerState const *const first,
                                 SchedulerState const &waiting) -> SchedulerState const * {
            if (first == nullptr || waiting.vruntime() < first->vruntime()) {
                return &waiting;
            }
            return first;
        };
        for (auto const &waiting: queue) {
            auto const is_owed = queue.is_eligible(waiting, terms);
            if (had_the_cpu || (waiting.m_fair.is_awaiting_first_run && !is_owed)) {
                if (waiting.virtual_deadline() < curr->virtual_deadline()) {
                    earlier = first_of(earlier, waiting);
                } else {
                    later = first_of(later, waiting);
                }
            }
            if (is_owed) {
                break;
            }
        }

        auto const zero = queue.zero_vruntime();
        auto const until_owed = [&](SchedulerState const &waiting) -> SchedDuration {
            return time_until_eligible(terms.total, terms.weight, waiting.vruntime() - zero,
                                       curr->weight());
        };
        if (earlier != nullptr) {
            left = std::min(left, until_owed(*earlier));
        }
        if (later != nullptr) {
            auto const until_curr_owes = time_until_ineligible(
                terms.total, terms.weight, curr->vruntime() - zero, curr->weight());
            left = std::min(left, std::max(until_owed(*later), until_curr_owes));
        }
        return ustl::Option<SchedTime>(at + left);
    }

    auto yield_thread(Scheduler &rq, Thread &curr, Thread *const target) const -> bool override {
        auto &queue = fair_rq(rq);
        queue.verify();

        if (target != nullptr) {
            DEBUG_ASSERT(&curr.scheduler_state() == queue.current());
            queue.m_nominated = target;
            return true;
        }

        // Nothing waits in the queue, so keep the current request.
        if (queue.num_queued() == 0) {
            return true;
        }

        auto &ctx = curr.scheduler_state();
        start_request(ctx);
        ctx.m_fair.has_yielded = true;
        return true;
    }

    [[nodiscard]]
    auto should_preempt_thread(Scheduler &rq, Thread &curr, Thread &target,
                               PreemptReason const &reason) const -> bool override {
        auto &queue = fair_rq(rq);
        switch (reason.kind) {
            case PreemptReason::Kind::Unpark:
                return true;
            case PreemptReason::Kind::ProfileChanged: {
                DEBUG_ASSERT(reason.old_ep != nullptr);
                auto const weight = target.scheduler_state().weight();
                if (&target == &curr) {
                    return weight < reason.old_ep->weight &&
                           evaluate_next_thread(queue, curr) != &curr;
                }
                return weight > reason.old_ep->weight &&
                       evaluate_next_thread(queue, curr) == &target;
            }
            case PreemptReason::Kind::SwitchedTo:
                if (&target == &curr) {
                    return true;
                }
                return evaluate_next_thread(queue, curr) == &target;
        }
        return false;
    }

    auto switched_from(Scheduler &rq, Thread &target) const -> void override {
        auto &queue = fair_rq(rq);
        if (&target.scheduler_state() == queue.current()) {
            queue.clear_current();
        }
        if (&target == queue.m_nominated) {
            queue.m_nominated = nullptr;
        }
    }

    [[nodiscard]]
    auto select_thread_cpu(Thread &thread, CpuNum const prev_cpu, UnparkOptions const options) const
        -> CpuNum override {
        if (!!(options & UnparkOptions::ThisCpu)) {
            return mm::CpuLocal::current_cpu();
        }

        auto const &affinity = thread.scheduler_state().cpu_affinity();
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
        if (!StealPolicy::enabled()) {
            return {};
        }
        auto const idle = waiter.scheduler_state().cpu_affinity().get_available_mask(
            Scheduler::peek_idle_mask() & Scheduler::peek_active_mask());
        if (idle.none()) {
            return {};
        }
        auto const runnable = fair_rq(rq).num_runnable();
        for (auto const *sd = rq.sched_domain(); sd != nullptr; sd = sd->parent()) {
            if (runnable < StealPolicy::min_runnable(*sd)) {
                continue;
            }
            for (auto const &group: sd->peer_groups()) {
                CpuNum found = INVALID_CPU_NUM;
                (group.span & idle).for_each([&](CpuNum const cpu) {
                    if (found == INVALID_CPU_NUM && !exclude.test(cpu) &&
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

    [[nodiscard]]
    auto balance(Scheduler &rq, BalanceMode const mode, Puller &puller) const -> usize override {
        if (!StealPolicy::enabled()) {
            return 0;
        }
        auto &queue = fair_rq(rq);
        if (mode == BalanceMode::Periodic) {
            auto const period = StealPolicy::balance_period();
            if (period.count() == 0) {
                return 0;
            }
            auto const at = time::SteadyClock::now();
            if (at < queue.m_next_balance) {
                return 0;
            }
            queue.m_next_balance = at + period;
        }

        puller.note_look();

        auto const thief = puller.thief_cpu();
        auto const thief_load = queue.load();
        auto const thief_is_idle = !(Weight{} < thief_load) && (rq.num_runnable() == 0);
        auto const eligible_peers = puller.allowed_victims() & Scheduler::peek_active_mask();

        for (auto const *sd = rq.sched_domain(); sd != nullptr; sd = sd->parent()) {
            auto const min_runnable = StealPolicy::min_runnable(*sd);
            auto max_batch = StealPolicy::max_batch(*sd);
            if (max_batch > MAX_BATCH) {
                max_batch = MAX_BATCH;
            }

            // Domain mean spans the thief and every active permitted CPU within sd->span().
            auto total = thief_load;
            usize cpus = 1;
            auto domain_others = sd->span() & eligible_peers;
            domain_others.set(thief, false);
            domain_others.for_each([&](CpuNum const cpu) {
                total += fair_rq(Scheduler::of(cpu)).load();
                cpus += 1;
            });

            auto victim_cpu = INVALID_CPU_NUM;
            Weight busiest{};
            for (auto const &group: sd->peer_groups()) {
                (group.span & eligible_peers).for_each([&](CpuNum const cpu) {
                    auto const &peer = fair_rq(Scheduler::of(cpu));
                    auto const peer_load = peer.load();
                    if (peer.num_runnable() >= min_runnable && busiest < peer_load) {
                        busiest = peer_load;
                        victim_cpu = cpu;
                    }
                });
            }
            if (victim_cpu == INVALID_CPU_NUM) {
                continue;
            }

            BalanceTerms const terms{.thief_load = thief_load,
                                     .thief_is_idle = thief_is_idle,
                                     .mean = total / static_cast<i64>(cpus),
                                     .min_runnable = min_runnable,
                                     .max_batch = max_batch};
            auto const pulled = puller.pull_from(
                victim_cpu,
                [&terms](Scheduler &victim_rq, Puller::IsMovableFn const is_movable,
                         std::span<Thread *> const out_batch) -> usize {
                    auto &victim_fair = fair_rq(victim_rq);
                    if (victim_fair.num_runnable() < terms.min_runnable) {
                        return 0;
                    }
                    auto const victim_load = victim_fair.load();
                    auto const amount = pull_amount(terms.thief_load, victim_load, terms.mean);
                    auto const gap =
                        terms.thief_load < victim_load ? victim_load - terms.thief_load : Weight{};
                    PullBudget<Weight> budget{amount, terms.max_batch, terms.thief_is_idle, gap};

                    usize count = 0;
                    usize scanned = 0;
                    victim_fair.for_each([&](SchedulerState &ctx) -> bool {
                        scanned += 1;
                        auto const more = scanned < MAX_SCAN;
                        auto *const queued = Thread::of(&ctx);
                        if (queued == victim_fair.m_nominated || !is_movable(*queued)) {
                            return more;
                        }
                        if (budget.offer(ctx.weight())) {
                            out_batch[count] = queued;
                            count += 1;
                        }
                        return more && count < out_batch.size() && !budget.done();
                    });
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
        auto &queue = fair_rq(rq);
        bool const active = rq.is_state_active();
        queue.for_each([&queue, active, &visit](SchedulerState &ctx) -> bool {
            auto *const thread = Thread::of(&ctx);
            if (active && thread == queue.m_nominated) {
                return true;
            }
            return visit(*thread);
        });
    }

  private:
    FORCE_INLINE
    static auto start_request(SchedulerState &object) -> void {
        object.m_fair.vdeadline =
            object.m_fair.vruntime + object.m_timeslice.length() / object.weight();
    }

    FORCE_INLINE
    static auto resume_request(SchedulerState &object) -> void {
        auto const left = SchedDuration{object.m_fair.request_left.div_ceil(object.weight())};
        object.m_fair.vdeadline = object.m_fair.vruntime + left;
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto owed_limit(SchedulerState const &object) -> WeightedTime {
        return WeightedTime{object.m_timeslice.length() * MAX_LAG_REQUESTS};
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto take_owed(SchedulerState &object, bool const is_alone) -> WeightedTime {
        auto &fair = object.m_fair;
        auto const limit = owed_limit(object);
        if (object.m_profile.inherited.inherited_weight == Weight{0}) {
            if (is_alone) {
                return fair.owed;
            }
            auto const aside = std::exchange(fair.debt_aside, WeightedTime{0});
            return std::max(fair.owed + aside, -limit);
        }

        // Debt accrued while carrying inherited weight is set aside so waiters are not stalled
        // behind service their owner consumed earlier.
        auto const debt = std::min(fair.owed, WeightedTime{0});
        fair.debt_aside = std::max(fair.debt_aside + debt, -limit);
        return fair.owed - debt;
    }

    static auto adjust_vlag(FairRunQueue &queue, SchedulerState &ctx, EnqueueOptions const options)
        -> void {
        auto const ideal_vruntime = queue.avg_vruntime();
        // |ctx| is outside the mean before insertion and shifts it on entry, so placement_lag()
        // inflates the initial offset to land |ctx| at its exact target lag afterwards.
        auto const others = queue.total_weight();
        auto const vlag = placement_lag(take_owed(ctx, others == Weight{0}), ctx.weight(), others);

        auto &timeslice = ctx.m_timeslice;
        if (!timeslice.is_custom_timeslice()) {
            timeslice.m_base = static_cast<u32>(scheduling_period().raw());
        }

        ctx.m_fair.vruntime = ideal_vruntime - vlag;
        if (!!(options & EnqueueOptions::Restore)) {
            resume_request(ctx);
        } else {
            start_request(ctx);
        }
    }

    FORCE_INLINE
    static auto update_vlag(FairRunQueue &queue, SchedulerState &object) -> void {
        auto const limit = owed_limit(object);
        auto const lag = queue.lag_of(object);
        object.m_fair.owed = std::clamp(weighted_offset(lag, object.weight()), -limit, limit);
        object.m_fair.request_left =
            weighted_offset(object.m_fair.vdeadline - object.m_fair.vruntime, object.weight());
    }

    FORCE_INLINE
    static auto collect_debt(FairRunQueue &queue) -> void {
        auto *const curr = queue.current();
        if (curr == nullptr || curr->m_fair.debt_aside == WeightedTime{0} ||
            !curr->runqueue_state().is_active() ||
            curr->m_profile.inherited.inherited_weight != Weight{0}) {
            return;
        }

        // Another contender joined the queue beside |curr|, so deferred PI debt can be repaid
        // against a non-singleton mean.
        update_vlag(queue, *curr);
        curr->runqueue_state().on_dequeue();
        adjust_vlag(queue, *curr, EnqueueOptions::Restore);
        curr->runqueue_state().on_enqueue();
    }

    [[nodiscard]]
    static auto try_to_delay_dequeue(FairRunQueue const &queue, SchedulerState &ctx,
                                     DequeueOptions const options) -> bool {
        if (!!(DequeueOptions::Delayed & options)) {
            return false;
        }

        auto const delayable = !!(DequeueOptions::Sleep & options);
        return has_feature(Feature::DelayDequeue) && delayable && !queue.is_eligible(ctx);
    }

    [[nodiscard]]
    FORCE_INLINE
    static auto evaluate_next_thread(FairRunQueue &queue, Thread &curr) -> Thread * {
        queue.verify();

        auto &curr_entity = curr.scheduler_state();
        auto const wants_to_run_on = curr_entity.discipline() == DisciplineKind::Normal &&
                                     curr_entity.runqueue_state().is_active();
        if (queue.empty()) {
            return wants_to_run_on ? &curr : nullptr;
        }

        auto const terms = queue.sums();
        auto iter = queue.begin();
        for (auto const last = queue.end(); iter != last; ++iter) {
            if (queue.is_eligible(*iter, terms)) {
                break;
            }
        }

        if (iter == queue.end()) {
            return wants_to_run_on ? &curr : nullptr;
        }

        if (wants_to_run_on && !curr_entity.m_fair.has_yielded &&
            queue.is_eligible(curr_entity, terms) &&
            curr_entity.virtual_deadline() <= iter->virtual_deadline()) {
            return &curr;
        }
        return Thread::of(&*iter);
    }

    [[nodiscard]]
    static auto pick_near(CpuNum const from, CpuMask const &candidates) -> CpuNum {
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

        // Fast idle bitmask probe in the cache-sharing domain before walking wider levels.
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
};

namespace {
    constexpr FairDiscipline FAIR_DISCIPLINE{};
} // namespace

auto fair_discipline() -> Discipline const & {
    return FAIR_DISCIPLINE;
}

} // namespace ours::task::sched
