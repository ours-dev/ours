/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/task/scheduler_features.hpp>

namespace ours::task {
auto has_feature(Feature features) -> bool {
    auto enabled = Feature{};

    if constexpr (SCHED_DELAY_DEQUEUE) {
        enabled |= Feature::DelayDequeue;
    }

    // TODO(SmallHuaZi): Feature::HpTick does not follow its switch, SCHED_HPTICK, and so is never
    // on.

    return (enabled & features) == features;
}
} // namespace ours::task
