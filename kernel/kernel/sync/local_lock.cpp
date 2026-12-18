/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/sync/local_lock.hpp>
#include <ours/task/thread.hpp>

namespace ours::sync {
/// A LocalLock guards data only the local CPU touches, so it has no state: what it excludes is
/// another task on this CPU, and disabling preemption is the whole lock. Callers that also race an
/// interrupt handler take it as `Guard<sync::LocalLock, IrqSave>`.
auto LocalLock::acquire() -> void {
    task::Thread::Current::preemption_state().disable_preemption();
}

auto LocalLock::release() -> void {
    task::Thread::Current::preemption_state().enable_preemption();
}
} // namespace ours::sync
