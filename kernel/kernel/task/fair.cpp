/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/balancer.hpp>
#include <ours/task/fair.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_config.hpp>
#include <ours/task/scheduler_features.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/thread.hpp>

#include <algorithm>
#include <utility>

#include <ustl/collections/intrusive/set.hpp>

namespace ours::task {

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
}

auto FairScheduler::evaluate_next_thread(Thread &curr) -> Thread * {
    m_queue.verify();

    auto &curr_entity = curr.scheduler_state();
    auto const wants_to_run_on =
        curr_entity.discipline() == Discipline::Normal && curr_entity.runqueue_state().is_active();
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
    Thread *next = std::exchange(m_nominated, nullptr);
    if (next == nullptr) [[likely]] {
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

auto FairScheduler::on_thread_unpark([[maybe_unused]] Thread &curr, Thread &thread,
                                     [[maybe_unused]] bool const preempted) -> CpuMask {
    m_queue.verify();
    thread.scheduler_state().m_fair.is_awaiting_first_run = true;
    return {};
}

auto FairScheduler::select_thread_cpu(Thread &thread, [[maybe_unused]] CpuNum const prev_cpu,
                                      [[maybe_unused]] UnparkOptions const options) -> CpuNum {
    return Scheduler::Balancer::select_target_cpu(&thread);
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

} // namespace ours::task
