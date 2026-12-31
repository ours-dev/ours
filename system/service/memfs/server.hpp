/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef MEMFS_SERVER_HPP
#define MEMFS_SERVER_HPP 1

#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>
#include <string_view>

#include "filesystem.hpp"
#include <loop/loop.hpp>
#include <prot/io.hpp>
#include <ustl/option.hpp>
#include <wire/wire.hpp>

namespace memfs {
/// The name root.cm routes the filesystem by. init's forwarded Open carries it, so it is an entry
/// of the outgoing directory, and the directory of that name is what a client gets.
inline constexpr auto EXPOSED_NAME = std::string_view{"tmp"};

/// One Filesystem over ours.io (<prot/io.hpp>), on one Loop: the connections, what each may do,
/// and where it is in its file or listing.
///
/// It speaks the protocol itself rather than through ioservice, whose Tree is read-only, and keeps
/// that library's order of the Open checks, since the order decides what a client learns. Two
/// answers are its own: FileTruncate without the right to write is AccessDenied, as btreefs
/// answers it, and FileAppend is NotSupported, since ignoring it would write over the file's start.
class Server final {
  public:
    /// Connections held at once: the outgoing directory, and each directory and file a client has
    /// open.
    static constexpr auto MAX_CONNECTIONS = usize{64};

    /// The Loop slots this server takes.
    static constexpr auto SLOTS = MAX_CONNECTIONS;

    /// The files hold at most |capacity| bytes together. |loop| must outlive the server.
    Server(loop::Loop &loop, u64 capacity);

    Server(Server const &) = delete;
    auto operator=(Server const &) -> Server & = delete;

    /// Serves the outgoing directory on |channel|, which stays the caller's on failure.
    [[nodiscard]]
    auto serve(ours::Uandle channel) -> ours::Status;

  private:
    /// What a client has open on its channel.
    struct Session {
        ours::Uandle channel;
        prot::io::Operations rights;
        OpenNode node;
        /// Where the next Read or Write of a file goes on from, or the next ReadDirents of a
        /// directory (OpenNode::entry_from()).
        u64 position = 0;
    };

    /// A row of the table, free while it has no session.
    class Connection final: public loop::Waiter {
      public:
        Server *server = nullptr;
        ustl::Option<Session> session;

      private:
        auto on_signals(ours::Signals observed) -> loop::Action override;
        auto on_rearm_failed(ours::Status cause) -> void override;
    };

    /// A free row, or null.
    [[nodiscard]]
    auto free_connection() -> Connection *;

    /// Puts |session| in the free row |connection| and waits on its channel, which stays the
    /// caller's on failure.
    [[nodiscard]]
    auto bind(Connection &connection, Session session) -> ours::Status;

    /// Reads one message off |connection|'s channel and answers it.
    auto serve_message(Connection &connection) -> loop::Action;

    // Each answers one request, and returns whether the connection goes on: not after a Close, nor
    // after a message that is malformed or not for this kind of node.
    [[nodiscard]]
    auto answer(Session &session, wire::Message message) -> bool;
    [[nodiscard]]
    auto on_close(Session const &session, wire::Message message) -> bool;
    [[nodiscard]]
    auto on_clone(Session const &session, wire::Message message) -> bool;
    [[nodiscard]]
    auto on_open(Session const &session, wire::Message message) -> bool;
    [[nodiscard]]
    auto on_unlink(Session const &session, wire::Message message) -> bool;
    [[nodiscard]]
    auto on_read_dirents(Session &session, wire::Message message) -> bool;
    [[nodiscard]]
    auto on_read(Session &session, wire::Message message) -> bool;
    [[nodiscard]]
    auto on_write(Session &session, wire::Message message) -> bool;
    [[nodiscard]]
    auto on_get_backing_memory(Session const &session, wire::Message message) -> bool;

    /// Opens what |request| names on its channel, or says why not, the channel being then still
    /// the caller's.
    [[nodiscard]]
    auto open(Session const &from, prot::io::OpenRequest const &request) -> ours::Status;

    loop::Loop *m_loop;
    Filesystem m_filesystem;
    std::array<Connection, MAX_CONNECTIONS> m_connections;

    // One message is served at a time, so all connections share these.
    std::array<u8, wire::MAX_MESSAGE_BYTES> m_request_bytes{};
    std::array<ours::Uandle, wire::MAX_MESSAGE_HANDLES> m_request_handles{};
    std::array<u8, wire::MAX_MESSAGE_BYTES> m_reply_bytes{};
};
} // namespace memfs

#endif // #ifndef MEMFS_SERVER_HPP
