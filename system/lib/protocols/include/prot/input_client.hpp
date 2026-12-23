/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef PROT_INPUT_CLIENT_HPP
#define PROT_INPUT_CLIENT_HPP 1

#include <prot/input.hpp>

#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ustl/result.hpp>

namespace prot::input {
/// Makes a connection to the keyboard, which the caller closes to give the keyboard up.
///
/// Behavior: walks /svc/ours.input.Keyboard.
///
/// Returns:
///   - Ok: the connection.
///   - Any other: why the protocol could not be reached.
[[nodiscard]]
auto connect() -> ustl::Result<ours::Uandle, ours::Status>;

/// Asks for the next keys, whose reply makes |connection| Readable.
///
/// Returns:
///   - Ok: the Read is queued.
///   - Any other: channel_write's answer, PeerClosed for a driver that is gone.
///
/// Pre:
///   - No Read of |connection| is unanswered.
[[nodiscard]]
auto send_read(ours::Uandle connection) -> ours::Status;

/// Takes the reply to send_read() off |connection|.
///
/// Returns:
///   - Ok: the reply, whose own status may be a refusal.
///   - PeerClosed: the driver is gone.
///   - InvArgs: what arrived is not a reply.
///   - Any other: channel_read's answer.
[[nodiscard]]
auto take_reply(ours::Uandle connection) -> ustl::Result<ReadReply, ours::Status>;
} // namespace prot::input

#endif // #ifndef PROT_INPUT_CLIENT_HPP
