/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_COMMON_HPP
#define OURS_TASK_SCHEDULER_COMMON_HPP 1

#include <ours/assert.hpp>
#include <ours/compiler.hpp>
#include <ours/task/scheduler_types.hpp>

#include <array>

#include <ffl/wider.hpp>

namespace ours::task {
/// How much heavier one priority is than the one below it, as an exact ratio: 49/40, so one level
/// is worth 22.5% more CPU and the thirty-one levels span a factor of about 542. This is the one
/// number that says what a priority means, so it is the input and the table is the output; a ratio,
/// not a decimal, because the kernel has no floating point (`-mno-sse`) and an exact rational makes
/// the generated values reproducible.
constexpr i64 WEIGHT_RATIO_NUMERATOR = 49;
constexpr i64 WEIGHT_RATIO_DENOMINATOR = 40;

/// How many priority levels there are. Raising this regenerates the table;
/// see the assertions below for the point at which the format runs out.
constexpr usize NUM_PRIORITIES = 32;

/// Priority to weight: generated, not written out, so each entry's relationship to the next (1.225
/// times) is the code and not a claim in a comment.
constexpr std::array<Weight, NUM_PRIORITIES> PRIORITY_TO_WEIGHT_MAP = [] {
    using Accumulator = ffl::Wider<i64>;

    // Guard digits carried below the stored format while stepping down the table: rounding to the
    // stored sixteen bits at every step would compound, worst at the bottom where one unit in the
    // last place is nearly a percent. Forty-eight spare bits put the per-step error far below the
    // final rounding; the widest intermediate is 70 bits, inside the 128-bit accumulator.
    constexpr usize GUARD_BITS = 48;
    constexpr Accumulator GUARD_HALF = Accumulator{1} << (GUARD_BITS - 1);

    std::array<Weight, NUM_PRIORITIES> map{};

    // Built downward from exactly 1.0, never upward from the smallest weight: the top is the value
    // every other entry is a fraction of, so it must be exact.
    auto accumulator = Accumulator{Weight::Format::ONE} << GUARD_BITS;
    map[NUM_PRIORITIES - 1] = Weight::from_raw(Weight::Format::ONE);

    for (usize i = NUM_PRIORITIES - 1; i > 0; --i) {
        accumulator = (accumulator * WEIGHT_RATIO_DENOMINATOR + WEIGHT_RATIO_NUMERATOR / 2) /
                      WEIGHT_RATIO_NUMERATOR;
        map[i - 1] = Weight::from_raw(static_cast<i64>((accumulator + GUARD_HALF) >> GUARD_BITS));
    }

    return map;
}();

constexpr Weight MIN_WEIGHT = PRIORITY_TO_WEIGHT_MAP[0];

constexpr Weight MID_WEIGHT = PRIORITY_TO_WEIGHT_MAP[NUM_PRIORITIES / 2];

constexpr Weight MAX_WEIGHT = PRIORITY_TO_WEIGHT_MAP[NUM_PRIORITIES - 1];

constexpr usize LOWEST_PRIORITY = 0;

constexpr usize HIGHEST_PRIORITY = NUM_PRIORITIES - 1;

constexpr usize DEFAULT_PRIORITY = HIGHEST_PRIORITY >> 1;
constexpr usize IDLE_PRIORITY = DEFAULT_PRIORITY >> 1;

/// The top of the range is exactly 1.0; everything that reads a weight as "a fraction of the
/// heaviest thread" depends on it.
static_assert(MAX_WEIGHT == Weight{1});

/// Adjacent entries stand in the declared ratio, within one rounding of the numerator: `map[i - 1]`
/// is `map[i] * DEN / NUM` carried at extra precision and rounded once, so the error does not drift
/// with the table's size.
static_assert(
    [] {
        for (usize i = 1; i < NUM_PRIORITIES; ++i) {
            auto const lower = PRIORITY_TO_WEIGHT_MAP[i - 1].raw() * WEIGHT_RATIO_NUMERATOR;
            auto const upper = PRIORITY_TO_WEIGHT_MAP[i].raw() * WEIGHT_RATIO_DENOMINATOR;
            auto const deviation = lower > upper ? lower - upper : upper - lower;
            if (deviation > WEIGHT_RATIO_NUMERATOR) {
                return false;
            }
        }
        return true;
    }(),
    "the generated weights do not stand in WEIGHT_RATIO_NUMERATOR/DENOMINATOR");

/// A higher priority has to mean a strictly larger weight. This is the guard on extending the
/// table: each step down divides by 1.225 while the format's resolution does not, so past about
/// fifty priorities at sixteen fractional bits adjacent entries round to the same number. The fix
/// then is more fractional bits in Weight, not a shorter table.
static_assert(
    [] {
        for (usize i = 1; i < NUM_PRIORITIES; ++i) {
            if (PRIORITY_TO_WEIGHT_MAP[i] <= PRIORITY_TO_WEIGHT_MAP[i - 1]) {
                return false;
            }
        }
        return true;
    }(),
    "the table has outgrown Weight's format; give it more fractional bits");

/// No weight may be zero: a thread that contributes nothing to the run queue's weight sum would
/// then divide by it.
static_assert(MIN_WEIGHT > Weight{0});

/// The smallest slice a thread is meant to be given in a single round. A constant, since it never
/// varied per CPU.
constexpr auto MIN_SCHED_GRANULARITY = Milliseconds(1);

/// The targeted latency: the window in which every runnable thread should get the CPU once, each
/// running for a slice proportional to its weight over the total weight of everything runnable. A
/// smaller target is better interactivity, paid for in switching cost and so in throughput.
constexpr auto TARGETED_LATENCY = Milliseconds(8);

/// How many granularity units make up one scheduling period.
constexpr usize SCHEDULING_PERIOD_GRANS = TARGETED_LATENCY / MIN_SCHED_GRANULARITY;

/// The unit the scheduling period is built from. It is TARGETED_LATENCY, not MIN_SCHED_GRANULARITY,
/// which is wrong: scheduling_period() answers 64 ms, and 64 ms is every thread's slice base today.
/// Correcting it multiplies the context-switch rate by eight, a behaviour change that belongs in
/// its own commit with its own measurements (docs/repairs/260917/kernel-task-sched.md).
constexpr SchedDuration SCHED_GRANULARITY = to_sched_duration(TARGETED_LATENCY);

/// The period in which every runnable thread executes once. A free function: it reads nothing
/// per-CPU.
FORCE_INLINE
constexpr auto scheduling_period() -> SchedDuration {
    return SCHED_GRANULARITY * static_cast<i64>(SCHEDULING_PERIOD_GRANS);
}

/// HIGHEST_PRIORITY is the table's last index, so the range is closed at both ends.
FORCE_INLINE
constexpr auto priority_to_weight(usize priority) -> Weight {
    DEBUG_ASSERT(LOWEST_PRIORITY <= priority && priority <= HIGHEST_PRIORITY);
    return PRIORITY_TO_WEIGHT_MAP[priority];
}

/// The virtual time a thread of |weight| is charged for |real| of CPU time. The Fair discipline
/// hands out equal virtual time, and virtual time is real time divided by weight: a heavier
/// thread's clock runs slower, so equal clocks mean it was given more real time. The scale is
/// anchored at MID_WEIGHT, the weight whose clock reads real time; DEFAULT_PRIORITY is one step
/// below it, so a default thread's clock runs 1.225 times as fast as the wall clock. Divides where
/// `weighted_offset()` multiplies; they are not interchangeable.
[[nodiscard]]
FORCE_INLINE
constexpr auto to_virtual_time(SchedDuration const real, Weight const weight) -> SchedDuration {
    DEBUG_ASSERT(weight > Weight{0});
    if (weight == MID_WEIGHT) {
        return real;
    }

    return real / (weight / MID_WEIGHT);
}

/// The CPU time a thread of |weight| has to be charged for its virtual time to advance by
/// |virtual_time|: the least that does, so a request timed with it is spent when the time is up.
/// The inverse of `to_virtual_time()`, through the same ratio, up to about 39 hours of CPU time.
[[nodiscard]]
FORCE_INLINE
constexpr auto to_real_time(SchedDuration const virtual_time, Weight const weight)
    -> SchedDuration {
    DEBUG_ASSERT(weight > Weight{0});
    if (weight == MID_WEIGHT) {
        return virtual_time;
    }

    return SchedDuration((WeightedTime(virtual_time) * (weight / MID_WEIGHT)).ceiling());
}

/// A thread's term in the run queue's weighted sum: |offset|, how far its virtual time stands from
/// the queue's zero, times its weight. The sum over the queue divided by the sum of the weights is
/// the weighted mean offset, which decides eligibility. The unit is weight times time, never
/// converted back with `to_virtual_time()`; the product is exact, so a term can be taken out of the
/// sum, or the sum moved to another zero, without a remainder.
[[nodiscard]]
FORCE_INLINE
constexpr auto weighted_offset(SchedDuration const offset, Weight const weight) -> WeightedTime {
    return WeightedTime(offset) * weight;
}

/// The weighted mean of the offsets whose weighted sum is |sum| and whose weights add up to
/// |weight_sum|, rounded down to a nanosecond: down, so a thread placed at the mean passes the
/// eligibility test, which compares against the exact mean.
[[nodiscard]]
FORCE_INLINE
constexpr auto weighted_mean_offset(WeightedTime const sum, Weight const weight_sum)
    -> SchedDuration {
    DEBUG_ASSERT(weight_sum > Weight{0});
    return SchedDuration((sum / weight_sum).floor());
}

/// The lag to place a thread of |weight| with, among threads whose weights add up to |present|, for
/// it to be owed |service| once it is one of them. A thread's lag is how far the mean is ahead of
/// its virtual time, and the service it is owed is that lag times its weight. A thread that joins
/// moves the mean toward itself: placed with a lag of `x`, it is left with
/// `x * present / (present + weight)`. That is half of it beside one thread of its own weight, and
/// what is lost is lost again at every placement. So it is placed with the lag it is to have,
/// `service / weight`, and with what it moves the mean by, `service / present`.
///
/// Rounded down to a nanosecond. The result is never smaller than the lag to be left with in
/// magnitude and has its sign, so a thread owed service is eligible once placed and one that owes
/// service is not. A thread that joins nobody is the mean itself, and has no lag whatever it is
/// placed with.
[[nodiscard]]
FORCE_INLINE
constexpr auto placement_lag(WeightedTime const service, Weight const weight, Weight const present)
    -> SchedDuration {
    if (present == Weight{0}) {
        return SchedDuration{0};
    }
    return SchedDuration((service / weight + service / present).floor());
}

/// Whether a thread at |offset| is owed service: it stands at or behind the weighted mean, `sum /
/// weight_sum`, compared without the division. |sum| and |weight_sum| have to be taken over the
/// same threads.
[[nodiscard]]
FORCE_INLINE
constexpr auto offset_is_eligible(WeightedTime const sum, Weight const weight_sum,
                                  SchedDuration const offset) -> bool {
    return sum >= weighted_offset(offset, weight_sum);
}

/// The CPU time the running thread, of |running| weight, has to be charged before a thread that
/// waits at |offset| is owed service. |sum| and |weight_sum| are those of offset_is_eligible(), with
/// the running thread in both: the mean moves with its virtual time and no other, and reaches
/// |offset| when the sum reaches |weight_sum| times it. Zero if the thread is owed service already.
///
/// The virtual time the sum lacks is rounded up past the exact quotient, so the thread is owed
/// service when the time is up, and not a nanosecond later.
[[nodiscard]]
FORCE_INLINE
constexpr auto time_until_eligible(WeightedTime const sum, Weight const weight_sum,
                                   SchedDuration const offset, Weight const running)
    -> SchedDuration {
    if (offset_is_eligible(sum, weight_sum, offset)) {
        return SchedDuration{0};
    }
    auto const lacking = (weighted_offset(offset, weight_sum) - sum) / running;
    return to_real_time(SchedDuration(lacking.floor() + 1), running);
}

/// The CPU time the running thread, of |running| weight and at |offset|, has to be charged before it
/// is not owed service any more. |sum| and |weight_sum| are as in time_until_eligible(). The mean
/// follows the thread at its share of the weights, so the thread catches up with it at the share of
/// the others, and there has to be another. Zero if the thread owes service already.
[[nodiscard]]
FORCE_INLINE
constexpr auto time_until_ineligible(WeightedTime const sum, Weight const weight_sum,
                                     SchedDuration const offset, Weight const running)
    -> SchedDuration {
    DEBUG_ASSERT(weight_sum > running);
    if (!offset_is_eligible(sum, weight_sum, offset)) {
        return SchedDuration{0};
    }
    auto const owed = (sum - weighted_offset(offset, weight_sum)) / (weight_sum - running);
    return to_real_time(SchedDuration(owed.floor() + 1), running);
}

/// MID_WEIGHT's clock reads real time.
static_assert(to_virtual_time(SchedDuration{1'000'000}, MID_WEIGHT) == SchedDuration{1'000'000});

/// A clock runs inversely to its weight, at every priority and for a millisecond and for a thousand
/// seconds: virtual time times weight is the same for the same real time, up to the conversion's
/// error (the rate kept in sixteen fractional bits, 1/2539 of itself at worst, and the quotient's
/// truncation). Multiplying instead of dividing fails it by the square of `weight / MID_WEIGHT`.
static_assert(
    [] {
        constexpr SchedDuration REALS[] = {
            SchedDuration{1'000'000},
            SchedDuration{1'000'000'000'000},
        };
        for (auto const real: REALS) {
            auto const expected = weighted_offset(real, MID_WEIGHT);
            for (usize i = 0; i < NUM_PRIORITIES; ++i) {
                auto const weight = PRIORITY_TO_WEIGHT_MAP[i];
                auto const virtual_time = to_virtual_time(real, weight);
                auto const deviation = weighted_offset(virtual_time, weight) - expected;
                if (deviation.absolute() > expected / i64{2048} + WeightedTime(SchedDuration{1})) {
                    return false;
                }
            }
        }
        return true;
    }(),
    "a thread's virtual time is not inversely proportional to its weight");

/// The heaviest thread's clock runs about 21 times slower than MID_WEIGHT's and the lightest's
/// about 26 times faster: the whole span of the table seen from its middle.
static_assert(to_virtual_time(SchedDuration{1'000'000}, MAX_WEIGHT) < SchedDuration{50'000});
static_assert(to_virtual_time(SchedDuration{1'000'000}, MAX_WEIGHT) > SchedDuration{45'000});
static_assert(to_virtual_time(SchedDuration{1'000'000}, MIN_WEIGHT) > SchedDuration{25'000'000});
static_assert(to_virtual_time(SchedDuration{1'000'000}, MIN_WEIGHT) < SchedDuration{26'000'000});
static_assert(to_virtual_time(SchedDuration{1'000'000}, priority_to_weight(DEFAULT_PRIORITY)) >
              SchedDuration{1'200'000});
static_assert(to_virtual_time(SchedDuration{1'000'000}, priority_to_weight(DEFAULT_PRIORITY)) <
              SchedDuration{1'250'000});

/// The same over eleven days, which a conversion that narrows its intermediate
/// to 64 bits gets wrong.
static_assert(to_virtual_time(SchedDuration{1'000'000'000'000'000}, MAX_WEIGHT) <
              SchedDuration{50'000'000'000'000});
static_assert(to_virtual_time(SchedDuration{1'000'000'000'000'000}, MAX_WEIGHT) >
              SchedDuration{45'000'000'000'000});
static_assert(to_virtual_time(SchedDuration{1'000'000'000'000'000}, MIN_WEIGHT) >
              SchedDuration{25'000'000'000'000'000});
static_assert(to_virtual_time(SchedDuration{1'000'000'000'000'000}, MIN_WEIGHT) <
              SchedDuration{26'000'000'000'000'000});

/// `to_real_time()` is the least CPU time that is enough, at every priority, up to an hour of
/// virtual time.
static_assert(
    [] {
        for (auto const weight: PRIORITY_TO_WEIGHT_MAP) {
            for (auto const span: {SchedDuration{1}, SchedDuration{1'000},
                                   SchedDuration{78'387'949}, SchedDuration{3'600'000'000'000}}) {
                auto const real = to_real_time(span, weight);
                if (to_virtual_time(real, weight) < span ||
                    to_virtual_time(real - SchedDuration{1}, weight) >= span) {
                    return false;
                }
            }
        }
        return true;
    }(),
    "to_real_time() is not the inverse of to_virtual_time()");

/// A term is exact: half of 3 is 1.5, not 1 or 2.
static_assert(weighted_offset(SchedDuration{3}, Weight::from_ratio(1, 2)) ==
              WeightedTime::from_ratio(3, 2));

/// A lone thread stands exactly at the mean, at every priority: its lag is
/// zero, not a rounding left over from dividing by a weight as small as 0.00185,
/// and a thread at the mean is eligible, the test being `>=`.
static_assert(
    [] {
        for (usize i = 0; i < NUM_PRIORITIES; ++i) {
            auto const weight = PRIORITY_TO_WEIGHT_MAP[i];
            for (auto const offset:
                 {SchedDuration{1}, SchedDuration{123'456'789}, SchedDuration{-98'765'432}}) {
                auto const sum = weighted_offset(offset, weight);
                if (weighted_mean_offset(sum, weight) != offset ||
                    !offset_is_eligible(sum, weight, offset)) {
                    return false;
                }
            }
        }
        return true;
    }(),
    "a lone thread does not stand at the weighted mean");

/// The mean is rounded down: the mean of 0 and 1 is 0, so a thread placed at the
/// mean is eligible, and so is one placed at the mean of -1 and 0, which is -1.
static_assert(
    [] {
        constexpr auto SUM = weighted_offset(SchedDuration{1}, MAX_WEIGHT);
        constexpr auto WEIGHT_SUM = MAX_WEIGHT + MAX_WEIGHT;
        constexpr auto NEGATIVE_SUM = weighted_offset(SchedDuration{-1}, MAX_WEIGHT);
        return weighted_mean_offset(SUM, WEIGHT_SUM) == SchedDuration{0} &&
               offset_is_eligible(SUM, WEIGHT_SUM, SchedDuration{0}) &&
               weighted_mean_offset(NEGATIVE_SUM, WEIGHT_SUM) == SchedDuration{-1} &&
               offset_is_eligible(NEGATIVE_SUM, WEIGHT_SUM, SchedDuration{-1});
    }(),
    "the weighted mean is not rounded down");

/// The weighted sum against the weight sum: two MID_WEIGHT threads whose offsets are 100 ms and 0
/// average to 50 ms, and only the one ahead of the average fails the eligibility test.
static_assert(
    [] {
        constexpr auto AHEAD = SchedDuration{100'000'000};
        constexpr auto BEHIND = SchedDuration{0};
        constexpr auto SUM =
            weighted_offset(AHEAD, MID_WEIGHT) + weighted_offset(BEHIND, MID_WEIGHT);
        constexpr auto WEIGHT_SUM = MID_WEIGHT + MID_WEIGHT;

        return weighted_mean_offset(SUM, WEIGHT_SUM) == SchedDuration{50'000'000} &&
               offset_is_eligible(SUM, WEIGHT_SUM, BEHIND) &&
               !offset_is_eligible(SUM, WEIGHT_SUM, AHEAD);
    }(),
    "the weighted sum does not average the offsets of its threads");

/// The running thread is part of the mean, in the sum and in the weights alike: a priority-31
/// thread running at 10 ms and a default thread waiting at 5 ms have a mean of about 9.8 ms, so the
/// waiting one is eligible and the running one, just ahead, is not.
static_assert(
    [] {
        constexpr auto RUNNING = SchedDuration{10'000'000};
        constexpr auto WAITING = SchedDuration{5'000'000};
        constexpr auto HEAVY = MAX_WEIGHT;
        constexpr auto LIGHT = priority_to_weight(DEFAULT_PRIORITY);
        constexpr auto SUM = weighted_offset(RUNNING, HEAVY) + weighted_offset(WAITING, LIGHT);
        constexpr auto WEIGHT_SUM = HEAVY + LIGHT;

        return offset_is_eligible(SUM, WEIGHT_SUM, WAITING) &&
               !offset_is_eligible(SUM, WEIGHT_SUM, RUNNING) &&
               !offset_is_eligible(weighted_offset(WAITING, LIGHT), WEIGHT_SUM, WAITING);
    }(),
    "the running thread is not part of the weighted mean");

/// After the time `time_until_eligible()` answers the waiting thread is owed service, for a running
/// thread and a waiting one at either end and the middle of the weight table; a microsecond before,
/// it is not. The waiting thread is 50 us of virtual time ahead of the running one.
static_assert(
    [] {
        constexpr Weight WEIGHTS[] = {MIN_WEIGHT, priority_to_weight(DEFAULT_PRIORITY), MID_WEIGHT,
                                      MAX_WEIGHT};
        constexpr auto AHEAD = SchedDuration{50'000};
        for (auto const running: WEIGHTS) {
            for (auto const waiting: WEIGHTS) {
                auto const sum_after = [&](SchedDuration const ran) {
                    return weighted_offset(AHEAD, waiting) +
                           weighted_offset(to_virtual_time(ran, running), running);
                };
                auto const weights = running + waiting;
                auto const wait =
                    time_until_eligible(sum_after(SchedDuration{0}), weights, AHEAD, running);
                if (!offset_is_eligible(sum_after(wait), weights, AHEAD) ||
                    offset_is_eligible(sum_after(wait - SchedDuration{1'000}), weights, AHEAD)) {
                    return false;
                }
            }
        }
        return true;
    }(),
    "a waiting thread is not owed service when it is said to be");

/// After the time `time_until_ineligible()` answers the running thread owes service, over the same
/// weights; a microsecond before, it does not. It starts 50 us of virtual time behind the other.
static_assert(
    [] {
        constexpr Weight WEIGHTS[] = {MIN_WEIGHT, priority_to_weight(DEFAULT_PRIORITY), MID_WEIGHT,
                                      MAX_WEIGHT};
        constexpr auto BEHIND = SchedDuration{-50'000};
        for (auto const running: WEIGHTS) {
            for (auto const waiting: WEIGHTS) {
                auto const weights = running + waiting;
                auto const is_owed_after = [&](SchedDuration const ran) {
                    auto const offset = BEHIND + to_virtual_time(ran, running);
                    return offset_is_eligible(weighted_offset(offset, running), weights, offset);
                };
                auto const wait = time_until_ineligible(weighted_offset(BEHIND, running), weights,
                                                        BEHIND, running);
                if (is_owed_after(wait) || !is_owed_after(wait - SchedDuration{1'000})) {
                    return false;
                }
            }
        }
        return true;
    }(),
    "a running thread does not owe service when it is said to");

/// A thread placed with its placement_lag() is left with the lag that is the service it is owed at
/// its weight, to two nanoseconds: at the ends and the middle of the weight table, beside threads
/// of the same weights and beside many, for a lag of either sign, taken at its own weight or at
/// another, with the mean taken as the queue takes it.
static_assert(
    [] {
        constexpr Weight WEIGHTS[] = {MIN_WEIGHT, priority_to_weight(DEFAULT_PRIORITY), MID_WEIGHT,
                                      MAX_WEIGHT};
        constexpr SchedDuration LAGS[] = {SchedDuration{0}, SchedDuration{1}, SchedDuration{-1},
                                          SchedDuration{64'000'000}, SchedDuration{-90'000}};
        for (auto const taken_at: WEIGHTS) {
            for (auto const weight: WEIGHTS) {
                for (auto const other: WEIGHTS) {
                    for (auto const present: {other, other * i64{31}}) {
                        for (auto const lag: LAGS) {
                            auto const service = weighted_offset(lag, taken_at);
                            auto const due = SchedDuration((service / weight).floor());
                            // The others stand at zero, so the mean before the thread joins is
                            // zero.
                            auto const offset = -placement_lag(service, weight, present);
                            auto const mean = weighted_mean_offset(weighted_offset(offset, weight),
                                                                   present + weight);
                            if ((mean - offset - due).absolute() > SchedDuration{2}) {
                                return false;
                            }
                        }
                    }
                }
            }
        }
        return true;
    }(),
    "a thread placed with its placement lag is not left owed the service it was");

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULER_COMMON_HPP
