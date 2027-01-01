/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_TASK_CPU_HOTPLUG_HPP
#define OURS_TASK_CPU_HOTPLUG_HPP 1

#include <ours/status.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/time/timer.hpp>
#include <ours/types.hpp>

#include <lockdep/lock_class.hpp>

namespace ours::task {
/// Takes |cpu| offline from any CPU, |cpu| included.
///
/// Behavior: stops Dpc workers within |deadline|, asks IdlePowerThread::transition() to drain
/// movable threads and halt within |deadline|, holds |cpu| in INIT, and transfers its timers and
/// Dpcs to the caller. A thread hard-pinned to |cpu| remains queued until |cpu| returns.
///
/// Returns:
///   - Status::Ok: |cpu| is offline and its timers and Dpcs were transferred.
///   - Status::InvArgs: |cpu| is not in the possible mask.
///   - Status::NotSupported: CPU hotplug is disabled or |cpu| owns the default clock source.
///   - Status::BadState: |cpu| is not online or no other active CPU remains.
///   - Status::TimeOut: Dpc stop or offline transition missed |deadline|; |cpu| is as it was.
///   - Status::NoResource: no memory for the Dpc workers |cpu| will need when it returns.
[[nodiscard]]
auto take_cpu_offline(CpuNum cpu, time::Deadline deadline) -> Status;

/// Restarts an offline |cpu| through the AP trampoline and restarts its Dpc workers.
///
/// Behavior: |cpu| resumes through IdlePowerThread::come_back(). If it does not arrive within the
/// bring-up timeout, or a CpuHotplugHook fails as it does, it remains offline and may be started
/// again.
///
/// Returns:
///   - Status::Ok: |cpu| is online and active again.
///   - Status::InvArgs: |cpu| is not in the possible mask.
///   - Status::NotSupported: CPU hotplug is disabled.
///   - Status::BadState: |cpu| is not offline or rejected startup IPIs.
///   - Status::TimeOut: |cpu| did not arrive in time and was left offline.
///   - any other: what the hook that failed answered; |cpu| was left offline.
[[nodiscard]]
auto bring_cpu_online(CpuNum cpu) -> Status;

/// The lock a CPU's going offline or coming back holds throughout. A subsystem whose control path
/// arms or disarms something on every online CPU (the sampling sessions' start and stop) takes it
/// first, before any lock of its own.
[[nodiscard]]
auto cpu_hotplug_lock() -> lockdep::Lock<sync::Mutex> &;

/// Runs registered CpuHotplugHook offline callbacks from highest to lowest level.
///
/// Pre:
///   - Called on the departing CPU in IdlePowerThread::go_offline_and_halt() with interrupts off.
auto run_offline_hooks() -> void;

/// Runs registered CpuHotplugHook online callbacks from lowest to highest level.
///
/// Behavior: at the first that fails, the offline callbacks of those before it are run, the last
/// first.
///
/// Returns:
///   - Status::Ok: every one ran.
///   - any other: what the one that failed answered; the CPU is as run_offline_hooks() leaves it.
///
/// Pre:
///   - Called on the returning CPU in IdlePowerThread::come_back() with interrupts off.
[[nodiscard]]
auto run_online_hooks() -> Status;
} // namespace ours::task

#endif // #ifndef OURS_TASK_CPU_HOTPLUG_HPP
