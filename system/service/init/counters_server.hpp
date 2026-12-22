/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef INIT_COUNTERS_SERVER_HPP
#define INIT_COUNTERS_SERVER_HPP 1

#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>

#include "pools.hpp"
#include <loop/loop.hpp>
#include <prot/counters.hpp>
#include <wire/wire.hpp>

/// The root's ours.boot.Counters: the built-in through which a component routed it gets the
/// kernel's measurement counters, the two read-only VMOs of <ours/counters.hpp>, and the only way to
/// them: no component gets either as a startup handle. It answers every Get with a duplicate of
/// each, both or none.
///
/// It is not a ResourceServer, whose reply carries one handle; the connection handling is the same
/// and the answer is not.
namespace init {
class CountersServer;

/// One connection of a CountersServer, as the root's pool keeps it. A program declares an array of
/// them for a CountersServer to use; only the server reads or writes what is inside. Trivially
/// destructible, so the root's ustl::LazyInit of them registers no destructor.
///
/// It is also the Waiter of its own Loop slot, as ResourceConnection is, and under the same
/// discipline: the pool is a global that never moves, an entry is bound again only after it was
/// released and the Loop has freed its slot, and the one thread that runs the Loop is also the one
/// that binds.
class CountersConnection final: public loop::Waiter {
  public:
    constexpr CountersConnection() = default;

  private:
    friend class CountersServer;

    /// What the Loop calls when the connection's wait fires: the server's handle() of this
    /// connection.
    auto on_signals(ours::Signals observed) -> loop::Action override;

    /// What the Loop calls when it could not arm the connection's wait again, after it has closed
    /// the channel and freed the slot: the server's rearm_failed() of this connection.
    auto on_rearm_failed(ours::Status cause) -> void override;

    /// The server whose connection this is, once bind() has taken the entry.
    CountersServer *m_server = nullptr;

    /// The connection's channel, the Loop's while the entry is in use. Invalid marks a free entry.
    ours::Uandle m_channel = ours::Uandle::Invalid;
};

/// Serves ours.boot.Counters on the connections a /svc Open routes to it, each on a Loop slot of
/// its own, one message per on_signals() (I4). Single-threaded, as everything in the root (D16).
class CountersServer final {
  public:
    /// Everything the server keeps, sized by the pools (pools.hpp): a ustl::LazyInit of the root's
    /// which main() builds.
    struct Storage {
        std::array<CountersConnection, MAX_COUNTERS_CONNECTIONS> connections;

        /// Where a connection's on_signals() reads the one message it handles: room for the
        /// largest a channel carries, so that a client that sends more than a Get cannot leave a
        /// message the read refuses.
        std::array<u8, wire::MAX_MESSAGE_BYTES> request_bytes;
        std::array<ours::Uandle, wire::MAX_MESSAGE_HANDLES> request_handles;

        /// Where Get's reply is encoded: the status form, or the Ok reply with both handles.
        std::array<u8, prot::counters::GET_REPLY_SIZE> reply_bytes;
        std::array<ours::Uandle, 2> reply_handles;
    };

    /// A server whose connections live in |storage| and wait on |loop|, and which hands out
    /// duplicates of |counts| and |names|: the two VMOs userboot gave the root, which stay the
    /// root's. A root started without them answers every Get with the failure of the duplicate.
    /// |storage| and |loop| must outlive it.
    CountersServer(Storage &storage, loop::Loop &loop, ours::Uandle counts, ours::Uandle names);

    CountersServer(CountersServer const &) = delete;
    auto operator=(CountersServer const &) -> CountersServer & = delete;

    /// Serves the protocol on |channel| as a new connection. The same answers as
    /// ResourceServer::bind(): on failure the channel is still the caller's, NoResource when every
    /// connection is in use.
    [[nodiscard]]
    auto bind(ours::Uandle channel) -> ours::Status;

  private:
    friend class CountersConnection;

    /// Handles what |observed| says happened on |connection|: one message, or its client gone.
    [[nodiscard]]
    auto handle(CountersConnection &connection, ours::Signals observed) -> loop::Action;

    /// Frees |connection|'s entry after the Loop failed to arm its wait again, and says so on the
    /// debug console. The Loop has closed the channel and freed the slot.
    auto rearm_failed(CountersConnection &connection, ours::Status cause) -> void;

    Storage *m_storage;
    loop::Loop *m_loop;
    ours::Uandle m_counts;
    ours::Uandle m_names;
};
} // namespace init

#endif // #ifndef INIT_COUNTERS_SERVER_HPP
