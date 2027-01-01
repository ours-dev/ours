/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_OBJECT_WAIT_HPP
#define OURS_OBJECT_WAIT_HPP 1

#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

namespace ours::time {
class Deadline;
} // namespace ours::time

namespace ours::object {
/// Waits until the object |handle| names asserts any of |signals|, the handle leaves the caller's
/// table, or |deadline| passes.
///
/// Behavior: level-triggered: a condition that already holds returns at once, and a |deadline|
/// already past makes it a poll. |observed| gets the signals asserted when the wait ended. This is
/// the whole of the waiting machinery, so that lib/syscall only has to move arguments.
///
/// Returns:
///   - Ok: a signal matched.
///   - TimeOut: the deadline passed first.
///   - Cancelled: the handle left the table under the wait, closed or consumed by a call such as
///     channel_write, or was revoked. |observed| then includes HandleClosed.
///   - BadHandle, AccessDenied: |handle| names nothing, or does not grant Wait.
auto wait_one(ours::Uandle handle, Signals signals, time::Deadline const &deadline,
              Signals *observed) -> Status;
} // namespace ours::object

#endif // #ifndef OURS_OBJECT_WAIT_HPP
