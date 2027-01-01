/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/sync/basic_lock_policy.hpp>
#include <ours/task/thread.hpp>

namespace ours::sync::priv {
auto disable_preemption() -> void {
    task::Thread::Current::preemption_state().disable_preemption();
}

auto enable_preemption() -> void {
    task::Thread::Current::preemption_state().enable_preemption();
}

} // namespace ours::sync::priv
