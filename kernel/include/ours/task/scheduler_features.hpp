/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_SCHEDULER_FEATURES_HPP
#define OURS_TASK_SCHEDULER_FEATURES_HPP 1

// USTL_ENABLE_ENUM_BITMASK below comes from here.
#include <ustl/util/enum_bits.hpp>

namespace ours::task {
// [[=bits::bitmask]]
enum class Feature {
    DelayDequeue = 0_bit,

    HpTick = 1_bit,
};
USTL_ENABLE_ENUM_BITMASK(Feature);

/// Whether every one of |features| is on.
///
/// Behavior: Feature::DelayDequeue follows SCHED_DELAY_DEQUEUE.
auto has_feature(Feature features) -> bool;

} // namespace ours::task

#endif // #ifndef OURS_TASK_SCHEDULER_FEATURES_HPP