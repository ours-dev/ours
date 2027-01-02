/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/cpu.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/schedule.hpp>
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

FORCE_INLINE
auto FairScheduler::start_request(SchedulerState &object) -> void {
    object.m_fair.vdeadline =
        object.m_fair.vruntime + object.m_timeslice.length() / object.weight();
}

FORCE_INLINE
auto FairScheduler::resume_request(SchedulerState &object) -> void {
    auto const left = SchedDuration{object.m_fair.request_left.div_ceil(object.weight())};
    object.m_fair.vdeadline = object.m_fair.vruntime + left;
}

/// How many of its own requests a thread may be owed, or owe, when placed.
constexpr i64 MAX_LAG_REQUESTS = 2;

FORCE_INLINE
auto FairScheduler::owed_limit(SchedulerState const &object) -> WeightedTime {
    return WeightedTime{object.m_timeslice.length() * MAX_LAG_REQUESTS};
}

FORCE_INLINE
auto FairScheduler::take_owed(SchedulerState &object, bool const is_alone) -> WeightedTime {
    auto &fair = object.m_fair;
    auto const limit = owed_limit(object);
    if (object.m_profile.inherited.inherited_weight == Weight{0}) {
        if (is_alone) {
            return fair.owed;
        }
        auto const aside = std::exchange(fair.debt_aside, WeightedTime{0});
        return std::max(fair.owed + aside, -limit);
    }

    // Debt accrued while carrying inherited weight is set aside so waiters are not stalled behind
    // service their owner consumed earlier.
    auto const debt = std::min(fair.owed, WeightedTime{0});
    fair.debt_aside = std::max(fair.debt_aside + debt, -limit);
    return fair.owed - debt;
}

auto FairScheduler::adjust_vlag(SchedulerState &ctx, EnqueueOptions const options) -> void {
    auto const ideal_vruntime = m_queue.avg_vruntime();
    // |ctx| is outside the mean before insertion and shifts it on entry, so placement_lag()
    // inflates the initial offset to land |ctx| at its exact target lag afterwards.
    auto const others = m_queue.total_weight();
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
auto FairScheduler::update_vlag(SchedulerState &object) -> void {
    auto const limit = owed_limit(object);
    auto const lag = m_queue.lag_of(object);
    object.m_fair.owed = std::clamp(weighted_offset(lag, object.weight()), -limit, limit);
    object.m_fair.request_left =
        weighted_offset(object.m_fair.vdeadline - object.m_fair.vruntime, object.weight());
}

FORCE_INLINE
auto FairScheduler::collect_debt() -> void {
    auto *const curr = m_queue.current();
    if (curr == nullptr || curr->m_fair.debt_aside == WeightedTime{0} ||
        !curr->runqueue_state().is_active() ||
        curr->m_profile.inherited.inherited_weight != Weight{0}) {
        return;
    }

    // Another contender joined the queue beside |curr|, so deferred PI debt can be repaid against
    // a non-singleton mean.
    update_vlag(*curr);
    curr->runqueue_state().on_dequeue();
    adjust_vlag(*curr, EnqueueOptions::Restore);
    curr->runqueue_state().on_enqueue();
}

auto FairScheduler::update_thread(Thread &curr, SchedDuration const elapsed) -> bool {
    m_queue.verify();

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
        m_queue.recenter();
        return true;
    }
    return false;
}

auto FairScheduler::try_to_delay_dequeue(SchedulerState &ctx, DequeueOptions const options) const
    -> bool {
    if (!!(DequeueOptions::Delayed & options)) {
        return false;
    }

    auto const delayable = !!(DequeueOptions::Sleep & options);
    return has_feature(Feature::DelayDequeue) && delayable && !m_queue.is_eligible(ctx);
}

auto FairScheduler::dequeue_thread(Thread &thread, DequeueOptions const options) -> bool {
    m_queue.verify();

    auto &ctx = thread.scheduler_state();
    if constexpr (SCHED_DELAY_DEQUEUE) {
        if (try_to_delay_dequeue(ctx, options)) {
            return false;
        }
    }

    auto const is_current_thread = (&ctx == m_queue.current());
    update_vlag(ctx);
    if (!is_current_thread) {
        m_queue.dequeue_object(ctx);
        m_queue.dec_queued();
    }
    ctx.runqueue_state().on_dequeue();

    // A Save/Restore pair re-keys the nominee in place; any genuine departure drops the nomination.
    if (&thread == m_nominated && !(options & DequeueOptions::Save)) {
        m_nominated = nullptr;
    }

    auto const count = num_runnable();
    DEBUG_ASSERT(count > 0, "Dequeueing from empty FairScheduler on CPU[{}]", m_cpu);
    m_num_runnable.store(count - 1, std::memory_order_relaxed);
    m_load.store(load() - ctx.weight(), std::memory_order_relaxed);

    return true;
}

auto FairScheduler::enqueue_thread(Thread &thread, EnqueueOptions const options) -> void {
    m_queue.verify();

    auto &ctx = thread.scheduler_state();
    adjust_vlag(ctx, options);

    auto const is_running =
        (&ctx == m_queue.current()) || (ctx.placement().state == Placement::State::Running);
    if (!is_running) {
        m_queue.enqueue_object(ctx);
        m_queue.inc_queued();
        ctx.runqueue_state().on_enqueue();
        collect_debt();
    } else {
        m_queue.set_current(ctx);
        ctx.runqueue_state().on_enqueue();
    }

    m_num_runnable.store(num_runnable() + 1, std::memory_order_relaxed);
    m_load.store(load() + ctx.weight(), std::memory_order_relaxed);
}

FORCE_INLINE
auto FairScheduler::evaluate_next_thread(Thread &curr) -> Thread * {
    m_queue.verify();

    auto &curr_entity = curr.scheduler_state();
    auto const wants_to_run_on = curr_entity.discipline() == DisciplineKind::Normal &&
                                 curr_entity.runqueue_state().is_active();
    if (m_queue.empty()) {
        return wants_to_run_on ? &curr : nullptr;
    }

    auto const terms = m_queue.sums();
    auto iter = m_queue.begin();
    for (auto const last = m_queue.end(); iter != last; ++iter) {
        if (m_queue.is_eligible(*iter, terms)) {
            break;
        }
    }

    if (iter == m_queue.end()) {
        return wants_to_run_on ? &curr : nullptr;
    }

    if (wants_to_run_on && !curr_entity.m_fair.has_yielded &&
        m_queue.is_eligible(curr_entity, terms) &&
        curr_entity.virtual_deadline() <= iter->virtual_deadline()) {
        return &curr;
    }
    return Thread::of(&*iter);
}

auto FairScheduler::pick_thread(Thread &curr) -> Thread * {
    Thread *next = m_nominated;
    if (next != nullptr) [[unlikely]] {
        // Clear only when set so ordinary reschedules avoid dirtying the slot.
        m_nominated = nullptr;
    } else {
        next = evaluate_next_thread(curr);
    }
    m_had_cpu = (next == &curr);
    return next;
}

auto FairScheduler::put_prev_thread(Thread &prev) -> void {
    m_queue.verify();

    m_queue.clear_current();
    auto &ctx = prev.scheduler_state();
    if (ctx.runqueue_state().is_active()) {
        m_queue.enqueue_object(ctx);
    }
}

auto FairScheduler::set_next_thread(Thread &next) -> void {
    m_queue.verify();

    auto &ctx = next.scheduler_state();
    if (ctx.runqueue_state().is_active()) {
        m_queue.dequeue_object(ctx);
    }
    m_queue.set_current(ctx);
    ctx.m_fair.is_awaiting_first_run = false;
    ctx.m_fair.has_yielded = false;
}

auto FairScheduler::next_event(SchedTime const at) -> ustl::Option<SchedTime> {
    m_queue.verify();

    auto const *const curr = m_queue.current();
    if (curr == nullptr) {
        return ustl::none();
    }

    auto left = (curr->m_fair.vdeadline - curr->m_fair.vruntime).mul_ceil(curr->weight());
    if (m_queue.empty()) {
        return ustl::Option<SchedTime>(at + left);
    }

    auto const had_the_cpu = m_had_cpu;
    auto const terms = m_queue.sums();

    // Among waiters that can cut |curr|'s slice short, track the earliest to become eligible both
    // with an earlier deadline (preempts as soon as eligible) and with a later deadline (preempts
    // once both eligible and |curr| becomes ineligible).
    SchedulerState const *earlier = nullptr;
    SchedulerState const *later = nullptr;
    auto const first_of = [](SchedulerState const *const first,
                             SchedulerState const &waiting) -> SchedulerState const * {
        if (first == nullptr || waiting.vruntime() < first->vruntime()) {
            return &waiting;
        }
        return first;
    };
    for (auto const &waiting: m_queue) {
        auto const is_owed = m_queue.is_eligible(waiting, terms);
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

    auto const zero = m_queue.zero_vruntime();
    auto const until_owed = [&](SchedulerState const &waiting) -> SchedDuration {
        return time_until_eligible(terms.total, terms.weight, waiting.vruntime() - zero,
                                   curr->weight());
    };
    if (earlier != nullptr) {
        left = std::min(left, until_owed(*earlier));
    }
    if (later != nullptr) {
        auto const until_curr_owes = time_until_ineligible(terms.total, terms.weight,
                                                           curr->vruntime() - zero, curr->weight());
        left = std::min(left, std::max(until_owed(*later), until_curr_owes));
    }
    return ustl::Option<SchedTime>(at + left);
}

auto FairScheduler::yield_thread(Thread &curr) -> void {
    m_queue.verify();

    // Nothing waits in the queue, so keep the current request.
    if (m_queue.num_queued() == 0) {
        return;
    }

    auto &ctx = curr.scheduler_state();
    start_request(ctx);
    ctx.m_fair.has_yielded = true;
}

auto FairScheduler::yield_to_thread([[maybe_unused]] Thread &curr, Thread &next) -> bool {
    m_queue.verify();
    DEBUG_ASSERT(&curr.scheduler_state() == m_queue.current());

    m_nominated = &next;
    return true;
}

auto FairScheduler::unpark_preempt([[maybe_unused]] Thread &curr, [[maybe_unused]] Thread &thread)
    -> bool {
    return true;
}

auto FairScheduler::profile_changed(Thread &curr, Thread &target, EffectiveProfile const &old_ep)
    -> bool {
    auto const weight = target.scheduler_state().weight();
    if (&target == &curr) {
        return weight < old_ep.weight && evaluate_next_thread(curr) != &curr;
    }
    return weight > old_ep.weight && evaluate_next_thread(curr) == &target;
}

auto FairScheduler::switched_from(Thread &target) -> void {
    if (&target.scheduler_state() == m_queue.current()) {
        m_queue.clear_current();
    }
    if (&target == m_nominated) {
        m_nominated = nullptr;
    }
}

auto FairScheduler::switched_to(Thread &curr, Thread &target) -> bool {
    if (&target == &curr) {
        return true;
    }
    return evaluate_next_thread(curr) == &target;
}

auto FairScheduler::find_idle_peer(Thread const &waiter, CpuMask const &except) const -> CpuMask {
    if (!StealPolicy::enabled()) {
        return {};
    }
    auto const idle = waiter.scheduler_state().cpu_affinity().get_available_mask(
        Scheduler::peek_idle_mask() & Scheduler::peek_active_mask());
    if (idle.none()) {
        return {};
    }
    auto const runnable = num_runnable();
    for (auto const *sd = Scheduler::of(m_cpu).sched_domain(); sd != nullptr; sd = sd->parent()) {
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

auto FairScheduler::on_thread_unpark(Thread &curr, Thread &thread, bool const preempted,
                                     CpuMask const &pending) -> CpuMask {
    m_queue.verify();
    thread.scheduler_state().m_fair.is_awaiting_first_run = true;
    auto const &waiter = (preempted && !curr.is_idle_thread() &&
                          curr.scheduler_state().discipline() == DisciplineKind::Normal)
                             ? curr
                             : thread;
    return find_idle_peer(waiter, pending);
}

auto FairScheduler::on_thread_affinity_changed(Thread &thread) -> CpuMask {
    return find_idle_peer(thread, {});
}

auto FairScheduler::pick_near(CpuNum const from, CpuMask const &candidates) -> CpuNum {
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

auto FairScheduler::select_thread_cpu(Thread &thread, CpuNum const prev_cpu,
                                      UnparkOptions const options) -> CpuNum {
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

auto FairScheduler::balance(BalanceMode const mode, Puller &puller) -> usize {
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

    auto const thief = puller.thief_cpu();
    auto const &here = Scheduler::of(thief);
    auto const thief_load = load();
    auto const thief_is_idle = !(Weight{} < thief_load) && (here.num_runnable() == 0);
    auto const eligible_peers = puller.allowed_victims() & Scheduler::peek_active_mask();

    for (auto const *sd = here.sched_domain(); sd != nullptr; sd = sd->parent()) {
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
            total += of(cpu).load();
            cpus += 1;
        });

        auto victim_cpu = INVALID_CPU_NUM;
        Weight busiest{};
        for (auto const &group: sd->peer_groups()) {
            (group.span & eligible_peers).for_each([&](CpuNum const cpu) {
                auto const &peer = of(cpu);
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
            [&terms](ISchedule &victim_schedule, Puller::IsMovableFn const &is_movable,
                     std::span<Thread *> const out_batch) -> usize {
                auto &victim_fair = static_cast<FairScheduler &>(victim_schedule);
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
                victim_fair.m_queue.for_each([&](SchedulerState &ctx) -> bool {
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

auto FairScheduler::on_cpu_offline() -> void {
    m_nominated = nullptr;
}

auto FairScheduler::for_each_waiting(ustl::function::Function<bool(Thread &)> const &visit)
    -> void {
    m_queue.for_each([this, &visit](SchedulerState &ctx) -> bool {
        auto *const thread = Thread::of(&ctx);
        if (thread == m_nominated) {
            return true;
        }
        return visit(*thread);
    });
}

} // namespace ours::task::sched
