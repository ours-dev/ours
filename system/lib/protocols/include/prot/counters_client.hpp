/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef PROT_COUNTERS_CLIENT_HPP
#define PROT_COUNTERS_CLIENT_HPP 1

#include <prot/counters.hpp>

#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ustl/result.hpp>

/// The client side of ours.boot.Counters, for user programs: how a component that a route reaches
/// the protocol gets the kernel's counters, from a path in its namespace rather than a startup
/// handle.
namespace prot::counters {
/// What a Get answers with: the two read-only VMOs of <ours/counters.hpp>, both the caller's.
struct Handles {
    /// The counts of every CPU.
    ours::Uandle counts;

    /// The descriptors that name them.
    ours::Uandle names;
};

/// The counters, from /svc/ours.boot.Counters in this process's namespace: one Get on a connection
/// of its own, closed after it. On failure: the connect's status (NotFound when no use of the
/// protocol is in the namespace), the epitaph a route that leads nowhere closed the connection
/// with, the reply's status (a root that does not hold the counters says so), PeerClosed for a
/// connection closed without one, InvArgs for an answer that is not a well-formed reply, or a
/// channel call's own. A failure leaves no handle open.
[[nodiscard]]
auto get() -> ustl::Result<Handles, ours::Status>;

/// The same Get on |connection|, a new connection to the protocol that the caller keeps.
[[nodiscard]]
auto get(ours::Uandle connection) -> ustl::Result<Handles, ours::Status>;
} // namespace prot::counters

#endif // PROT_COUNTERS_CLIENT_HPP
