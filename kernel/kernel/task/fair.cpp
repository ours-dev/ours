#include <ours/task/fair.hpp>
#include <ours/task/run_queue.hpp>
#include <ours/task/schedule.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_config.hpp>
#include <ours/task/scheduler_features.hpp>
#include <ours/task/scheduler_state.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/tick_device.hpp>
#include <ours/time/timer_queue.hpp>

#include <algorithm>
#include <utility>

#include "ours/task/scheduler_profiles.hpp"
#include <logz4/log.hpp>
#include <mtl/ratio.hpp>
#include <ustl/collections/intrusive/set.hpp>
#include <ustl/mem/address_of.hpp>

namespace ours::task {
class Observer {
    using Self = RunQueue;

  public:
    static auto on_insert() -> void;

    static auto on_erase() -> void;

    static auto on_rotate(SchedulerState &before, SchedulerState &after) -> void;

    static auto propagate(SchedulerState &object, SchedulerState &terminal) -> void;

    static auto copy(SchedulerState &from, SchedulerState &to) -> void;
};

// FairRunQueue itself -- all of Fair's per-CPU state -- is declared in
// fair.hpp and held directly by the per-CPU RunQueue.

auto FairRunQueue::term_of(SchedulerState &object) const -> WeightedTime {
    return weighted_offset(object.vruntime() - zero_vruntime_, object.weight());
}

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

auto FairRunQueue::sums() const -> Sums {
    auto terms = Sums{total_vruntime_, weight_sum_};
    if (current_ && current_->runqueue_state().is_active()) {
        terms.total += term_of(*current_);
        terms.weight += current_->weight();
    }
    return terms;
}

/// RelativeWeightedOwnedVirtualTime(i) = Weight(i) * (OwnedVirtualTime(i) - ZeroVirtualTime);
/// RelativeWeightedOwnedVirtualTimeSum = \Sum RelativeWeightedOwnedVirtualTime(i)
/// WeightedOwnedVirtualTimeSum = RelativeWeightedOwnedVirtualTimeSum + ZeroVirtualTime * TotalWeight
///
/// If ZeroVirtualTime will be plus Delta, then
///     RelativeWeightedOwnedVirtualTime(i) -= Weight(i) * Delta
/// ctx that
///     RelativeWeightedOwnedVirtualTimeSum -= Delta * TotalWeight
///
/// The sum here is the tree's alone, so it is moved by the tree's weight. The
/// running thread's term is not stored: sums() takes it from its vruntime at
/// the zero of the moment.
///
/// Nothing in the tree has to be searched for: it is ordered by deadline, so its
/// leftmost is not the thread with the smallest virtual time, and the weighted
/// mean is already in the two sums.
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

/// First, `IdealServiceVirtualTime` is same to all task.
///
/// Lag(i) = IdealServiceTime - OwnedServiceTime(i)
///        = Weight(i) * (IdealServiceVirtualTime - OwnedServiceVirtualTime(i))
///
/// Out of \Sum Lag(i) = \Sum Weight(i) * (`IdealServiceVirtualTime` - OwnedServiceVirtualTime(i))
///                    = \Sum Weight(i) * (`IdealServiceVirtualTime` - OwnedServiceVirtualTime(i))
///                    = TotalWeight * `IdealServiceVirtualTime` - \Sum Weight(i) * OwnedServiceVirtualTime(i)
///                    = TotalWeight * `IdealServiceVirtualTime` - WeightedOwnedVirtualTimeSum
///                    = 0
/// ctx `IdealServiceVirtualTime` = WeightedOwnedVirtualTimeSum / TotalWeight
///                              = WeightedAverageOwnedVirtualTime
///
/// When the lag of a task is greater than or equal to zero, it is eligible,
/// otherwise ineligible.
///
/// The code tests it as `WeightedOwnedVirtualTimeSum >= Weight * (OwnedVirtualTime(i)
/// - ZeroVirtualTime)` with TotalWeight in the place of Weight, the running thread
/// counted in the sum and in the weight, without the division.
auto FairRunQueue::is_eligible(SchedulerState const &object) const -> bool {
    auto const terms = sums();
    return offset_is_eligible(terms.total, terms.weight, object.vruntime() - zero_vruntime_);
}

/// Stateless: implements the EEVDF algorithm only. All per-CPU state lives
/// in FairRunQueue (fair.hpp), held by the per-CPU RunQueue -- one shared Fair
/// instance serves every CPU, fetching the queue from the RunQueue it is handed.
class Fair final {
    using Self = Fair;

  public:
    auto enqueue_thread(RunQueue &, Thread *, EnqueueOptions) -> Status;
    auto dequeue_thread(RunQueue &, Thread *, DequeueOptions) -> Status;

    auto yield_thread(RunQueue &, Thread *) -> void;
    auto yield_to_thread(RunQueue &, Thread *, Thread *) -> Status;

    auto evaluate_next_thread(RunQueue &, Thread *) -> Thread *;
    auto put_prev_thread(RunQueue &, Thread *) -> void;
    auto set_next_thread(RunQueue &, Thread *) -> void;
    auto slice_left(RunQueue &, Thread *) -> SchedDuration;

    auto update_thread(RunQueue &, Thread *curr) -> void;

    auto on_thread_init(RunQueue &, Thread *) -> void;
    auto on_thread_dead(RunQueue &, Thread *) -> void;
    auto on_thread_unpark(RunQueue &, Thread *) -> void;
    auto on_thread_tick(RunQueue &, Thread *, bool queued) -> void;
    auto unpark_preempt(RunQueue &runtime, Thread *thread, Thread *curr, UnparkOptions) -> Status;

    [[nodiscard]]
    auto profile_changed_preempt(RunQueue &, Thread *curr, Thread *thread,
                                 EffectiveProfile const &old) -> bool;

    /// Not the migrate_thread/select_target_cpu of the Schedule interface --
    /// Fair's versions need the per-CPU RunQueue that only this discipline's
    /// callers have on hand. Signatures differ, so the Scheduler uses the
    /// interface defaults; Fair's migrate/select_target are for in-discipline
    /// callers only.
    auto migrate_thread(RunQueue &, Thread *, CpuNum) -> Status;
    auto select_target_cpu(RunQueue &, Thread *) -> CpuNum;

    auto override_thread_base_profile(RunQueue &, Thread *, BaseProfile const &) -> Status;

    [[nodiscard]]
    auto num_queued(RunQueue &runtime) const -> usize {
        return runtime.queue<Discipline::Normal>().num_queued();
    }

  private:
    auto try_to_delay_dequeue(RunQueue &, SchedulerState &, DequeueOptions) -> bool;

    auto adjust_vlag(RunQueue &runtime, SchedulerState &object, EnqueueOptions) -> void;

    auto update_vlag(RunQueue &runtime, SchedulerState &object) -> void;

    auto set_next_object(RunQueue &runtime, SchedulerState &object) -> void;

    static auto start_request(SchedulerState &object) -> void;

    static auto resume_request(SchedulerState &object) -> void;

    static auto owed_limit(SchedulerState const &object) -> WeightedTime;

    static auto take_owed(SchedulerState &object, bool is_alone) -> WeightedTime;

    auto collect_debt(RunQueue &runtime) -> void;
};

/// Starts a request of |object| where its virtual time stands now: one slice of
/// service, due when the virtual time has advanced by as much. A request starts
/// when the thread is placed in the queue, unless it was taken out only to be
/// placed again (resume_request()), when the last one is spent and when the
/// thread yields. It is not started again when the thread loses the CPU or gets
/// it: while the thread is in the queue, how much of it is left is what the
/// deadline is ahead by, and is kept nowhere else.
FORCE_INLINE
auto Fair::start_request(SchedulerState &object) -> void {
    object.m_fair.vdeadline =
        object.m_fair.vruntime + to_virtual_time(object.m_timeslice.length(), object.weight());
}

/// Goes on with the request |object| had when it left the queue, from where its
/// virtual time stands now. As much service is left of it as there was, at
/// whatever weight, so the thread has as much CPU time left to its end. Rounded
/// up to a nanosecond: a request that is not spent does not end by being moved.
FORCE_INLINE
auto Fair::resume_request(SchedulerState &object) -> void {
    auto const left = SchedDuration((object.m_fair.request_left / object.weight()).ceiling());
    object.m_fair.vdeadline = object.m_fair.vruntime + left;
}

/// How many of its own requests a thread may be owed, or owe, when it is placed.
constexpr i64 MAX_LAG_REQUESTS = 2;

/// The most service |object| may be owed, or owe, when it is placed. A request is
/// one slice of service at every weight, and MID_WEIGHT's lag for it is the slice
/// itself.
FORCE_INLINE
auto Fair::owed_limit(SchedulerState const &object) -> WeightedTime {
    return weighted_offset(object.m_timeslice.length() * MAX_LAG_REQUESTS, MID_WEIGHT);
}

/// The service |object| is owed as it is placed, given what it left the queue
/// with.
///
/// A thread that others wait for is placed as one that owes nothing. It would
/// have to pay before it runs, and those that wait for it, whose weight it
/// carries, would wait for a debt that is not theirs. The debt is set aside, and
/// so is what the thread comes to owe between two placements while it carries
/// their weight. The first placement after the last of them is gone asks for all
/// of it, up to the limit of what a thread may owe: what it had of the CPU over
/// its share is lent and not given.
///
/// Unless the thread is alone on its CPU there (|is_alone|): it is the mean, and
/// can owe nothing. The debt stays aside until it has a thread to pay it to
/// (collect_debt()). That is the common case, not a rare one: the thread a lock
/// is let go for is queued only after its weight is taken back, and it may be
/// the only other one of the CPU, and the one the debt is owed to.
FORCE_INLINE
auto Fair::take_owed(SchedulerState &object, bool const is_alone) -> WeightedTime {
    auto &fair = object.m_fair;
    auto const limit = owed_limit(object);
    if (object.m_profile.inherited.inherited_weight == Weight{0}) {
        if (is_alone) {
            return fair.owed;
        }
        auto const aside = std::exchange(fair.debt_aside, WeightedTime{0});
        return std::max(fair.owed + aside, -limit);
    }

    auto const debt = std::min(fair.owed, WeightedTime{0});
    fair.debt_aside = std::max(fair.debt_aside + debt, -limit);
    return fair.owed - debt;
}

auto Fair::adjust_vlag(RunQueue &runtime, SchedulerState &ctx, EnqueueOptions const options)
    -> void {
    auto &rq = runtime.queue<Discipline::Normal>();
    auto ideal_vruntime = rq.avg_vruntime();
    // |ctx| is not in the mean yet and moves it once it is, so it is placed with
    // more than the lag it is to have. That lag is the service it left with at
    // the weight it has now, which need not be the one it left with.
    auto const others = rq.total_weight();
    auto vlag = placement_lag(take_owed(ctx, others == Weight{0}), ctx.weight(), others);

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

/// Records what |object| leaves the queue with: what it is owed, within two of
/// its requests either way, and what is left of its request.
///
/// A thread that competes stays within about one request of the mean, but a
/// thread that joins or leaves with a lag moves the mean for all the others. A
/// lag is given back in full at the next placement (placement_lag()), so without
/// the bound what such moves add up to would stay with the thread for good.
///
/// Both are recorded as service and not as virtual time, so that a change of the
/// thread's weight before then changes the lag and not what the thread is owed,
/// which the others would pay for.
FORCE_INLINE
auto Fair::update_vlag(RunQueue &runtime, SchedulerState &object) -> void {
    auto const limit = owed_limit(object);
    auto const lag = runtime.queue<Discipline::Normal>().lag_of(object);
    object.m_fair.owed = std::clamp(weighted_offset(lag, object.weight()), -limit, limit);
    object.m_fair.request_left =
        weighted_offset(object.m_fair.vdeadline - object.m_fair.vruntime, object.weight());
}

/// Asks the running thread for a debt it still has aside, now that another
/// thread has been queued beside it: it is placed again where it stands, owing
/// what it does. Whether it then loses the CPU is for the reschedule that
/// follows a wakeup to say.
auto Fair::collect_debt(RunQueue &runtime) -> void {
    auto &ctx = runtime.current_thread()->scheduler_state();
    if (ctx.discipline() != Discipline::Normal || !ctx.runqueue_state().is_active()) {
        return;
    }
    if (ctx.m_fair.debt_aside == WeightedTime{0} ||
        ctx.m_profile.inherited.inherited_weight != Weight{0}) {
        return;
    }

    update_vlag(runtime, ctx);
    ctx.runqueue_state().on_dequeue();
    adjust_vlag(runtime, ctx, EnqueueOptions::Restore);
    ctx.runqueue_state().on_enqueue();
}

auto Fair::update_thread(RunQueue &runtime, Thread *curr) -> void {
    runtime.queue<Discipline::Normal>().verify();

    // No early return on a zero interval: charge_current() already declines to
    // move the mark then, adding zero is a no-op, and the deadline test below
    // still has to run -- a thread whose request is already spent must be
    // preempted on this tick whether or not the clock advanced since the last.
    auto const elapsed = runtime.charge_current();

    auto &ctx = curr->scheduler_state();

    ctx.m_exec_runtime += elapsed;
    ctx.m_fair.vruntime += to_virtual_time(elapsed, ctx.weight());

    // Both sides are read on the virtual clock: vdeadline is some vruntime plus
    // one or more requests, so whatever offset vruntime started from cancels, and
    // the test holds once about one request of real time has been charged since
    // vdeadline was last set (about, because the weight scaling truncates).
    // exec_runtime() is the other clock, which does not start where vruntime does
    // and is not scaled by the weight.
    if (ctx.m_fair.vruntime >= ctx.virtual_deadline()) {
        runtime.mark_preempt_pending();

        start_request(ctx);

        // A thread that is only ever re-picked reaches no placement or lag, and its
        // offset from the zero would grow with its clock until it saturates.
        runtime.queue<Discipline::Normal>().recenter();
    }
}

auto Fair::try_to_delay_dequeue(RunQueue &runtime, SchedulerState &ctx, DequeueOptions options)
    -> bool {
    if (!!(DequeueOptions::Delayed & options)) {
        return false;
    }

    auto delayable = !!(DequeueOptions::Sleep & options);
    if (has_feature(Feature::DelayDequeue) && delayable &&
        !runtime.queue<Discipline::Normal>().is_eligible(ctx)) {
        return true;
    }

    return false;
}

auto Fair::dequeue_thread(RunQueue &runtime, Thread *thread, DequeueOptions options) -> Status {
    auto &rq = runtime.queue<Discipline::Normal>();
    rq.verify();

    auto const current_thread = runtime.current_thread();
    auto const is_current_thread = thread == current_thread;
    update_thread(runtime, current_thread);

    auto &ctx = thread->scheduler_state();
    if constexpr (SCHED_DELAY_DEQUEUE) {
        if (try_to_delay_dequeue(runtime, ctx, options)) {
            return Status::Delayed;
        }
    }

    update_vlag(runtime, ctx);
    if (!is_current_thread) {
        rq.dequeue_object(ctx);
        rq.dec_queued();
    }
    ctx.runqueue_state().on_dequeue();

    return Status::Ok;
}

auto Fair::enqueue_thread(RunQueue &runtime, Thread *thread, EnqueueOptions options) -> Status {
    auto &rq = runtime.queue<Discipline::Normal>();
    rq.verify();

    auto const current_thread = runtime.current_thread();
    auto const is_current_thread = thread == current_thread;

    auto &ctx = thread->scheduler_state();

    if (is_current_thread) {
        adjust_vlag(runtime, ctx, options);
    }

    update_thread(runtime, current_thread);

    if (!is_current_thread) {
        adjust_vlag(runtime, ctx, options);
    }

    if (!is_current_thread) {
        rq.enqueue_object(ctx);
        rq.inc_queued();
    }
    ctx.runqueue_state().on_enqueue();

    if (!is_current_thread) {
        collect_debt(runtime);
    }

    return Status::Ok;
}

auto Fair::on_thread_tick(RunQueue &runtime, Thread *curr, bool queued) -> void {
    runtime.queue<Discipline::Normal>().verify();
    update_thread(runtime, curr);

    if (queued) {
        curr->preemption_state().add_pending();
    }
}

auto Fair::on_thread_init(RunQueue &runtime, Thread *thread) -> void {
    runtime.queue<Discipline::Normal>().verify();
    [[maybe_unused]]
    auto &ctx = thread->scheduler_state();
}

auto Fair::on_thread_dead(RunQueue &runtime, Thread *thread) -> void {
    runtime.queue<Discipline::Normal>().verify();
    [[maybe_unused]]
    auto &ctx = thread->scheduler_state();
}

/// The thread has just been made runnable again. By the time this runs
/// Scheduler::unpark() has already enqueued it, so placement -- the vlag
/// compensation in adjust_vlag() -- is done; what is left is the bookkeeping
/// that only the wakeup path knows.
auto Fair::on_thread_unpark(RunQueue &runtime, Thread *thread) -> void {
    runtime.queue<Discipline::Normal>().verify();

    // Where the wakeup landed. Nothing else records this, and it is what a
    // future select_target_cpu() needs to keep a woken thread near the cpu
    // that woke it rather than scattering it across the machine.
    thread->scheduler_state().m_wake_cpu = runtime.which_cpu();
    thread->scheduler_state().m_fair.is_awaiting_first_run = true;
}

/// In order to provide latency guarantees for different request sizes
/// EEVDF selects the best runnable task from two criteria:
///  (1) the task must be eligible (must be owed service)
///
///  (2) from those tasks that meet (1), we select the one
///      with the earliest virtual deadline.
///
/// The running thread is one of them, though it is off the tree, unless it has
/// just given the CPU up. It keeps the CPU at an equal deadline, and when no
/// other thread is owed service.
auto Fair::evaluate_next_thread(RunQueue &runtime, Thread *curr) -> Thread * {
    auto &rq = runtime.queue<Discipline::Normal>();
    rq.verify();

    // The running thread is charged before the walk. The scheduler picks before
    // put_prev_thread() charges it, so otherwise the mean holds it up to a slice
    // behind the waiters, who were charged in full when they last stopped: a
    // waiter is then ahead of the mean, ineligible, and the running thread is
    // picked again for another whole slice.
    auto &curr_entity = curr->scheduler_state();
    auto const wants_to_run_on =
        curr_entity.discipline() == Discipline::Normal && curr_entity.runqueue_state().is_active();
    if (wants_to_run_on) {
        update_thread(runtime, curr);
    }

    auto iter = rq.begin();
    for (auto const last = rq.end(); iter != last; ++iter) {
        if (rq.is_eligible(*iter)) {
            break;
        }
    }

    if (iter == rq.end()) {
        if (wants_to_run_on) {
            return curr;
        }
        return nullptr;
    }

    if (wants_to_run_on && !curr_entity.m_fair.has_yielded && rq.is_eligible(curr_entity) &&
        curr_entity.virtual_deadline() <= iter->virtual_deadline()) {
        return curr;
    }
    return Thread::of(&*iter);
}

auto Fair::put_prev_thread(RunQueue &runtime, Thread *prev) -> void {
    auto &rq = runtime.queue<Discipline::Normal>();
    rq.verify();

    auto &ctx = prev->scheduler_state();

    // |prev| is still active on this queue: deactivate_thread() did not remove it,
    // so charge it as the running thread before it is enqueued again.
    auto const active = ctx.runqueue_state().is_active();
    if (active) {
        update_thread(runtime, prev);
    }
    rq.clear_current();
    if (active) {
        rq.enqueue_object(ctx);
    }
}

auto Fair::set_next_object(RunQueue &runtime, SchedulerState &ctx) -> void {
    auto &rq = runtime.queue<Discipline::Normal>();
    rq.verify();

    // Dequeue only when still marked active so set_next_object() cannot dequeue twice.
    if (ctx.runqueue_state().is_active()) {
        rq.dequeue_object(ctx);
    }
    rq.set_current(ctx);
    ctx.m_fair.is_awaiting_first_run = false;
    ctx.m_fair.has_yielded = false;
}

/// The preemption deadline that ends the slice is set by the scheduler after
/// this, from slice_left() (Scheduler::set_next_thread()), so Fair arms no timer
/// of its own.
auto Fair::set_next_thread(RunQueue &runtime, Thread *next) -> void {
    runtime.queue<Discipline::Normal>().verify();

    auto &ctx = next->scheduler_state();
    set_next_object(runtime, ctx);
}

/// Until the request of |next| is spent, or sooner, until a waiting thread would
/// win the pick from it. That happens by the running thread's clock alone: no
/// wakeup and no block tells the CPU, so unless it picks again then, the thread
/// waits for the rest of the request. A waiting thread wins once it is owed
/// service itself and |next|, while that still is, has no earlier deadline.
///
/// Which of them count depends on how |next| came to run:
///
///  - It had the CPU already and won the pick against them. They all count, so
///    it goes on for as long as it would win.
///  - It came from the queue. Then a thread that woke and has not run since
///    counts, if its deadline comes before those of all who are owed service, so
///    that it would be the next pick. Had it owed nothing it would have had its
///    chance at the CPU at its wakeup, and that is only put off. A thread that
///    had the CPU since does not count: it waits for its turn, and would
///    otherwise cut the slice short the moment it is level with |next|, and
///    |next| its own in turn, over and over.
///
/// The walk ends at the first thread that is owed service, as the pick's does:
/// it is next once |next| owes, and nobody behind it is before that.
auto Fair::slice_left(RunQueue &runtime, Thread *next) -> SchedDuration {
    auto &rq = runtime.queue<Discipline::Normal>();
    rq.verify();

    auto &ctx = next->scheduler_state();
    // The thread switched to becomes the current one after this.
    auto const had_the_cpu = next == runtime.current_thread();

    // Of those that count, the first to be owed service: among the ones that win as
    // soon as they are, and among the ones that also have to wait for |next| to owe.
    SchedulerState const *earlier = nullptr;
    SchedulerState const *later = nullptr;
    auto const first_of = [](SchedulerState const *const first, SchedulerState const &waiting) {
        if (first == nullptr || waiting.vruntime() < first->vruntime()) {
            return &waiting;
        }
        return first;
    };
    for (auto const &waiting: rq) {
        auto const is_owed = rq.is_eligible(waiting);
        if (had_the_cpu || (waiting.m_fair.is_awaiting_first_run && !is_owed)) {
            if (waiting.virtual_deadline() < ctx.virtual_deadline()) {
                earlier = first_of(earlier, waiting);
            } else {
                later = first_of(later, waiting);
            }
        }
        if (is_owed) {
            break;
        }
    }

    auto const sum = rq.total_vruntime();
    auto const weights = rq.total_weight();
    auto const until_owed = [&](SchedulerState const &waiting) {
        return time_until_eligible(sum, weights, waiting.vruntime() - rq.zero_vruntime(),
                                   ctx.weight());
    };
    auto left = to_real_time(ctx.m_fair.vdeadline - ctx.m_fair.vruntime, ctx.weight());
    if (earlier != nullptr) {
        left = std::min(left, until_owed(*earlier));
    }
    if (later != nullptr) {
        auto const until_next_owes =
            time_until_ineligible(sum, weights, ctx.vruntime() - rq.zero_vruntime(), ctx.weight());
        left = std::min(left, std::max(until_owed(*later), until_next_owes));
    }
    return left;
}

/// |curr| voluntarily gives up the cpu.
///
/// Under EEVDF the pick is "the eligible object with the earliest virtual
/// deadline", so yielding is not a requeue -- it is giving up that earliest
/// deadline. What is left of the request is given up and another one started,
/// which puts the deadline one whole request out, while leaving eligibility (and
/// therefore long-run fairness) untouched. A whole request is as far as it goes,
/// however often the thread yields.
///
/// That deadline can still be the earliest, for a thread that is owed much or
/// whose requests are short, and a thread that yields until another one has done
/// something would then hold the CPU against it. So the thread also stays out of
/// the pick it asks for here: any other that is owed service comes before it.
auto Fair::yield_thread(RunQueue &runtime, Thread *curr) -> void {
    auto &rq = runtime.queue<Discipline::Normal>();
    rq.verify();

    // Nothing else to yield to; charging time and moving the deadline would
    // only penalise |curr| when no other thread could take the CPU.
    if (!rq.num_queued()) {
        return;
    }

    // Charge what it has used so far, so the deadline is pushed out from an
    // up-to-date vruntime rather than a stale one.
    update_thread(runtime, curr);

    auto &ctx = curr->scheduler_state();
    start_request(ctx);
    ctx.m_fair.has_yielded = true;

    runtime.mark_preempt_pending();
}

auto Fair::yield_to_thread(RunQueue &runtime, Thread *curr, Thread *next) -> Status {
    runtime.queue<Discipline::Normal>().verify();

    if (!next->scheduler_state().runqueue_state().is_active()) {
        return Status::BadState;
    }

    update_thread(runtime, curr);
    runtime.nominate_next_thread(next);
    return Status::Ok;
}

auto Fair::unpark_preempt(RunQueue &runtime, Thread *thread, Thread *curr, UnparkOptions)
    -> Status {
    return Status::Unimplemented;
}

/// By the pick made now, for a change that can put a waiting thread ahead: of a
/// waiting thread that got heavier, if it is the one picked, and of the running
/// thread when it got lighter, if another one is. A thread's deadline comes
/// nearer when it gets heavier and moves away when it gets lighter, and what it
/// is owed changes only as others begin or cease to wait for it (take_owed()).
///
/// For a change the other way the pick is not asked, as it could still name a
/// waiting thread. A running thread goes on after it has come to owe service, to
/// the end of its request, while others that are owed some wait for their turn
/// (slice_left()). A pick in the middle of that ends the turn, whatever the
/// change was, and the owner of a lock would lose the CPU by being hurried on.
///
/// The change moves the mean as well, which can make a third thread the pick.
/// That one waits for the next reschedule.
auto Fair::profile_changed_preempt(RunQueue &runtime, Thread *curr, Thread *thread,
                                   EffectiveProfile const &old) -> bool {
    auto const weight = thread->scheduler_state().weight();
    if (thread == curr) {
        return weight < old.weight && evaluate_next_thread(runtime, curr) != curr;
    }
    return weight > old.weight && evaluate_next_thread(runtime, curr) == thread;
}

/// Changes |thread|'s base profile.
///
/// A queued thread's position depends on its weight, so the weight cannot be
/// changed in place: the thread comes off the runqueue, the profile changes,
/// and it goes back on. That is the same dance Scheduler::Pi::common() does
/// around a priority-inheritance change, for the same reason.
///
/// TODO(SmallHuaZi): fold the new base into the effective profile through
/// EffectiveProfile::notify_base_profile_overrided(), which is still empty, so
/// this path reorders the thread before the weight changes. Profile::
/// recompute_effective_profile() is declared without a definition; wire that
/// before switching this call site to it.
auto Fair::override_thread_base_profile(RunQueue &runtime, Thread *thread,
                                        BaseProfile const &profile) -> Status {
    if (profile.discipline != Discipline::Normal) {
        // A different discipline is a different schedule's thread; moving it
        // is the Scheduler's job, not ours.
        return Status::Unsupported;
    }

    auto &rq = runtime.queue<Discipline::Normal>();
    rq.verify();

    auto &ctx = thread->scheduler_state();
    auto const queued = ctx.runqueue_state().is_active();
    if (queued) {
        update_thread(runtime, thread);
        update_vlag(runtime, ctx);
        rq.dequeue_object(ctx);
        rq.dec_queued();
    }

    ctx.m_profile.base = profile;
    ctx.m_profile.effective.notify_base_profile_overrided();

    if (queued) {
        // Re-place it: adjust_vlag() recomputes vruntime and vdeadline from the
        // weight it now has, which is the whole point of the round trip.
        adjust_vlag(runtime, ctx, EnqueueOptions::Restore);
        rq.enqueue_object(ctx);
        rq.inc_queued();
    }

    return Status::Ok;
}

/// The one object of the discipline, and the reference the Scheduler is given to
/// it. Fair is defined in this file, so the reference is made here, where the
/// class is complete (Scheduler::schedule_of()).
namespace {
    constinit Fair FAIR_SCHEDULE;
} // namespace

auto fair_schedule() -> ustl::Ref<Schedule> {
    return ustl::Ref<Schedule>{FAIR_SCHEDULE};
}

} // namespace ours::task