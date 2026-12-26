/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_TYPES_HPP
#define OURS_TASK_SCHEDULER_TYPES_HPP 1

#include <ours/chrono.hpp>
#include <ours/compiler.hpp>
#include <ours/task/types.hpp>

#include <ffl/fixed.hpp>
#include <ustl/chrono/duration.hpp>
#include <ustl/util/enum_bits.hpp>

namespace ours::task {
/// A task's weight, in fixed point. Anchored at MID_WEIGHT == 1.0, the weight whose virtual clock
/// runs at real time: lighter priorities lie below 1.0 and heavier ones above it, and a thread's
/// effective weight or a run queue's sum adds them directly. Signed although positive, since
/// SchedDuration and SchedTime are signed and a single unsigned operand would promote a subtraction
/// that goes slightly negative to an enormous value. Sixteen fractional bits keep the weights of
/// the thirty-two priorities apart (the assertions in scheduler_common.hpp).
using Weight = ffl::Fixed<i64, 16>;
/// The scheduler's time and duration, in nanoseconds: fixed-point with zero fractional bits so they
/// share one arithmetic with Weight (`duration * weight` and `vruntime / weight_sum` are ordinary
/// operators, with widening, rounding and saturation decided in one place). A time and a duration
/// are the same type, so `time + time` compiles; that is taken deliberately, the alternative being
/// a phantom tag parameter ffl does not have.
using SchedDuration = ffl::Fixed<i64, 0>;
using SchedTime = ffl::Fixed<i64, 0>;
/// A weight times a time: the unit of the Fair run queue's weighted sum. Sixteen fractional bits,
/// the same as Weight, so a whole number of nanoseconds times a weight is a whole number of units:
/// a term is held exactly, and taken out again leaves the sum as it was however often the queue's
/// zero is moved. The range is up to about 39 hours (2^47 nanoseconds) and it saturates beyond, far
/// more than the offsets it holds. The same type as Weight, as SchedDuration is the same type as
/// SchedTime.
using WeightedTime = ffl::Fixed<i64, 16>;
/// Bandwidth share of one CPU (`capacity / deadline`), stored with thirty fractional bits so
/// sub-nanosecond period scaling widens through 128-bit intermediates without drift while signed
/// thirty-three-bit integer headroom holds uncapped sums across deep inheritance chains.
using Utilization = ffl::Fixed<i64, 30>;

/// The boundary between the kernel clock and the scheduler's arithmetic. The kernel clock is typed
/// (`TimePoint<SteadyClock>`), a typing worth keeping outside the scheduler though it cannot
/// survive inside it; these three functions are the only places the conversion is spelled.
FORCE_INLINE
constexpr auto to_sched_time(TimePoint<> when) -> SchedTime {
    return SchedTime(when.time_since_epoch().count());
}

/// Templated over the period so the readable constants keep their units: `Milliseconds(8)` says
/// what it is in a way `8'000'000` does not.
template <typename Rep, typename Period>
FORCE_INLINE
constexpr auto to_sched_duration(std::chrono::duration<Rep, Period> duration) -> SchedDuration {
    return SchedDuration(duration_cast<Duration>(duration).count());
}

FORCE_INLINE
constexpr auto to_time_point(SchedTime when) -> TimePoint<> {
    return TimePoint<>(Duration(when.raw()));
}

enum class EnqueueOptions;
enum class DequeueOptions;

// [[=bits::bitmask]]
enum class UnparkOptions {
    None,
    Initial = (1 << 0),
    ThisCpu = (1 << 1),
};
USTL_ENABLE_ENUM_BITMASK(UnparkOptions);

class ISchedule;
class Scheduler;
class FairScheduler;
class DeadlineScheduler;

struct DeadlineParams;
struct DeadlineDynamicState;
struct BaseProfile;

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULER_TYPES_HPP
