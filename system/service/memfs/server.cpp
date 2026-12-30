/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "server.hpp"

#include <ours/vdso.hpp>

#include <algorithm>
#include <utility>

#include <ioservice/tree.hpp>

namespace memfs {
namespace {
    using ours::Signals;
    using ours::Status;
    using ours::Uandle;
    using prot::io::Flags;
    using prot::io::Operations;

    /// What the outgoing directory is served with, the ceiling of what a client may ask. root.cm
    /// offers rw*: a right it states and this lacks is AccessDenied on the forwarded Open, and
    /// fshost's mount point dies with it.
    constexpr auto SERVED_RIGHTS = prot::io::RW_STAR_DIR;

    constexpr auto ALL_OPERATIONS =
        Operations::Connect | Operations::ReadBytes | Operations::WriteBytes | Operations::Execute |
        Operations::GetAttributes | Operations::UpdateAttributes | Operations::Enumerate |
        Operations::Traverse | Operations::ModifyDirectory;

    /// The rights a file connection keeps, the ones the file protocol uses.
    constexpr auto FILE_OPERATIONS = Operations::GetAttributes | Operations::ReadBytes |
                                     Operations::WriteBytes | Operations::UpdateAttributes;

    constexpr auto CREATION_FLAGS = Flags::FlagMaybeCreate | Flags::FlagMustCreate;

    /// What an Open may ask and is not given here. A client served without it would wait for an
    /// event that never comes, speak the wrong protocol, or write where it did not mean to.
    constexpr auto CUT_FLAGS = Flags::ProtocolNode | Flags::FlagSendRepresentation |
                               Flags::FlagCreateAsUnnamedTemporary | Flags::FileAppend;

    auto rights_of(Flags const flags) -> Operations {
        return static_cast<Operations>(std::to_underlying(flags) &
                                       std::to_underlying(ALL_OPERATIONS));
    }

    auto any_of(Flags const flags, Flags const bits) -> bool {
        return (flags & bits) != Flags::None;
    }

    auto holds(Operations const rights, Operations const bits) -> bool {
        return (rights & bits) == bits;
    }

    /// Whether |flags| accept the kind of node |protocol| names: by naming it, or by naming none.
    auto allows(Flags const flags, Flags const protocol) -> bool {
        return any_of(flags, protocol) || !any_of(flags, prot::io::MASK_KNOWN_PROTOCOLS);
    }

    /// Whether a node of |kind| can be opened with |flags|: Ok, or what refuses it.
    auto judge(Flags const flags, NodeKind const kind) -> Status {
        if (kind == NodeKind::Directory) {
            if (!allows(flags, Flags::ProtocolDirectory)) {
                if (allows(flags, Flags::ProtocolFile)) {
                    return Status::NotFile;
                }
                return Status::BadType;
            }
            if (any_of(flags, Flags::FileTruncate)) {
                return Status::InvArgs;
            }
            return Status::Ok;
        }
        if (!allows(flags, Flags::ProtocolFile)) {
            if (allows(flags, Flags::ProtocolDirectory)) {
                return Status::NotDir;
            }
            return Status::BadType;
        }
        if (any_of(flags, Flags::FileTruncate) && !any_of(flags, Flags::PermWriteBytes)) {
            return Status::AccessDenied;
        }
        return Status::Ok;
    }

    /// Writes |encoded| on |channel|. A client that is gone gets nothing, and the PeerClosed that
    /// follows ends its connection.
    auto reply(Uandle const channel, ustl::Result<wire::Message, Status> const &encoded) -> void {
        // Every reply here fits a message, so encoding one does not fail.
        auto const message = encoded.unwrap();
        auto _ = ours::channel_write(channel, ours::ChannelWriteOptions::None, message.bytes.data(),
                                     static_cast<u32>(message.bytes.size()), message.handles.data(),
                                     static_cast<u32>(message.handles.size()));
    }

    /// Closes the channel of an Open or a Clone, after an epitaph saying |status|: neither has a
    /// reply to carry it.
    auto refuse(Uandle const channel, Status const status) -> void {
        auto bytes = std::array<u8, wire::STATUS_FORM_SIZE>{};
        reply(channel, wire::encode_epitaph(bytes, status));
        auto _ = ours::uandle_close(channel);
    }
} // namespace

auto Server::Connection::on_signals(Signals const observed) -> loop::Action {
    if (!(observed & Signals::Readable)) {
        session.reset();
        return loop::Action::Close;
    }
    return server->serve_message(*this);
}

auto Server::Connection::on_rearm_failed(Status) -> void {
    session.reset();
}

Server::Server(loop::Loop &loop, u64 const capacity) : m_loop(&loop), m_filesystem(capacity) {
    for (auto &connection: m_connections) {
        connection.server = this;
    }
    // The first name in an empty filesystem: there is room for it.
    auto _ = m_filesystem.root().create(EXPOSED_NAME, NodeKind::Directory).unwrap();
}

auto Server::serve(Uandle const channel) -> Status {
    auto *const connection = free_connection();
    if (connection == nullptr) {
        return Status::NoResource;
    }
    return bind(*connection,
                {.channel = channel, .rights = SERVED_RIGHTS, .node = m_filesystem.root()});
}

auto Server::free_connection() -> Connection * {
    auto const found = std::ranges::find_if(
        m_connections, [](Connection const &row) { return row.session.is_none(); });
    if (found == m_connections.end()) {
        return nullptr;
    }
    return &*found;
}

auto Server::bind(Connection &connection, Session session) -> Status {
    auto const channel = session.channel;
    connection.session = ustl::some(std::move(session));
    auto const armed = m_loop->add(channel, Signals::Readable | Signals::PeerClosed, connection);
    if (armed.is_err()) {
        connection.session.reset();
        return armed.unwrap_err();
    }
    return Status::Ok;
}

auto Server::serve_message(Connection &connection) -> loop::Action {
    auto &session = *connection.session;
    auto num_bytes = u32{0};
    auto num_handles = u32{0};
    if (auto const status = ours::channel_read(
            session.channel, ours::ChannelReadOptions::None, m_request_bytes.data(),
            m_request_handles.data(), static_cast<u32>(m_request_bytes.size()),
            static_cast<u32>(m_request_handles.size()), &num_bytes, &num_handles);
        status != Status::Ok) {
        connection.session.reset();
        return loop::Action::Close;
    }
    auto const handles = std::span{m_request_handles}.first(num_handles);
    if (answer(session,
               {.bytes = std::span{m_request_bytes}.first(num_bytes), .handles = handles})) {
        return loop::Action::Rearm;
    }
    // Nobody took what the message carried.
    for (auto const handle: handles) {
        auto _ = ours::uandle_close(handle);
    }
    connection.session.reset();
    return loop::Action::Close;
}

auto Server::answer(Session &session, wire::Message const message) -> bool {
    auto const header = wire::decode_header(message.bytes, wire::Direction::ToServer);
    if (header.is_err()) {
        return false;
    }
    switch (header->ordinal) {
        case prot::io::CLOSE.ordinal:
            return on_close(session, message);
        case prot::io::CLONE.ordinal:
            return on_clone(session, message);
        case prot::io::OPEN.ordinal:
            return on_open(session, message);
        case prot::io::UNLINK.ordinal:
            return on_unlink(session, message);
        case prot::io::READ_DIRENTS.ordinal:
            return on_read_dirents(session, message);
        case prot::io::READ.ordinal:
            return on_read(session, message);
        case prot::io::WRITE.ordinal:
            return on_write(session, message);
        case prot::io::GET_BACKING_MEMORY.ordinal:
            return on_get_backing_memory(session, message);
        default:
            return false;
    }
}

auto Server::on_close(Session const &session, wire::Message const message) -> bool {
    auto const request = prot::io::decode_close(message);
    if (request.is_ok()) {
        reply(session.channel,
              prot::io::encode_close_reply(m_reply_bytes, request->txid, {.status = Status::Ok}));
    }
    return false;
}

auto Server::on_clone(Session const &session, wire::Message const message) -> bool {
    auto const request = prot::io::decode_clone(message);
    if (request.is_err()) {
        return false;
    }
    auto *const connection = free_connection();
    if (connection == nullptr) {
        refuse(request->request, Status::NoResource);
        return true;
    }
    if (auto const status = bind(
            *connection,
            {.channel = request->request, .rights = session.rights, .node = session.node.clone()});
        status != Status::Ok) {
        refuse(request->request, status);
    }
    return true;
}

auto Server::on_open(Session const &session, wire::Message const message) -> bool {
    auto const request = prot::io::decode_open(message);
    if (request.is_err() || session.node.kind() != NodeKind::Directory) {
        return false;
    }
    if (auto const status = open(session, *request); status != Status::Ok) {
        refuse(request->object, status);
    }
    return true;
}

auto Server::open(Session const &from, prot::io::OpenRequest const &request) -> Status {
    auto const flags = request.flags;
    auto const requested = rights_of(flags);
    auto const creates = any_of(flags, CREATION_FLAGS);

    // What the connection may do comes before what is there, so that one without TRAVERSE learns
    // no name.
    if (!ioservice::is_valid_path(request.path)) {
        return Status::BadPath;
    }
    if (request.path != "." && !holds(from.rights, Operations::Traverse)) {
        return Status::AccessDenied;
    }
    // What a connection opens never holds more than it does.
    if ((requested & ~from.rights) != Operations::None) {
        return Status::AccessDenied;
    }
    if (creates && !holds(from.rights, Operations::ModifyDirectory)) {
        return Status::AccessDenied;
    }
    if (any_of(flags, CUT_FLAGS)) {
        return Status::NotSupported;
    }

    auto opened = from.node.open(request.path);
    if (opened.is_err() && (!creates || opened.unwrap_err() != Status::NotFound)) {
        return opened.unwrap_err();
    }
    if (opened.is_ok() && any_of(flags, Flags::FlagMustCreate)) {
        return Status::AlreadyExists;
    }
    // A directory is made only when the flags name nothing else.
    auto const kind = [&] {
        if (opened.is_ok()) {
            return opened->kind();
        }
        if (allows(flags, Flags::ProtocolFile) || !allows(flags, Flags::ProtocolDirectory)) {
            return NodeKind::File;
        }
        return NodeKind::Directory;
    }();
    if (auto const status = judge(flags, kind); status != Status::Ok) {
        return status;
    }

    // Everything that can refuse the Open comes before making the node, and its watch before
    // emptying it, so that a refused Open costs a client nothing it had.
    auto *const connection = free_connection();
    if (connection == nullptr) {
        return Status::NoResource;
    }
    if (opened.is_err()) {
        opened = from.node.create(request.path, kind);
        if (opened.is_err()) {
            return opened.unwrap_err();
        }
    }
    auto rights = requested;
    if (kind == NodeKind::File) {
        rights &= FILE_OPERATIONS;
    }
    if (auto const status =
            bind(*connection,
                 {.channel = request.object, .rights = rights, .node = std::move(opened).unwrap()});
        status != Status::Ok) {
        return status;
    }
    if (any_of(flags, Flags::FileTruncate)) {
        connection->session->node.truncate();
    }
    return Status::Ok;
}

auto Server::on_unlink(Session const &session, wire::Message const message) -> bool {
    auto const request = prot::io::decode_unlink(message);
    if (request.is_err() || session.node.kind() != NodeKind::Directory) {
        return false;
    }
    auto const status = [&] {
        auto const path = request->path;
        if (path == "." || !ioservice::is_valid_path(path)) {
            return Status::BadPath;
        }
        auto needed = Operations::ModifyDirectory;
        if (path.contains('/')) {
            needed |= Operations::Traverse;
        }
        if (!holds(session.rights, needed)) {
            return Status::AccessDenied;
        }
        return session.node.unlink(path);
    }();
    reply(session.channel, prot::io::encode_unlink_reply(m_reply_bytes, request->txid, status));
    return true;
}

auto Server::on_read_dirents(Session &session, wire::Message const message) -> bool {
    auto const request = prot::io::decode_read_dirents(message);
    if (request.is_err() || session.node.kind() != NodeKind::Directory) {
        return false;
    }
    auto const listed = [&] -> prot::io::ReadDirentsReply {
        if (!holds(session.rights, Operations::Enumerate)) {
            return {.status = Status::AccessDenied};
        }
        auto const payload = prot::io::reply_payload(m_reply_bytes);
        auto writer = prot::io::DirentWriter(
            payload.first(std::min<u64>(request->max_bytes, payload.size())));
        auto entry = session.node.entry_from(session.position);
        while (entry.is_some()) {
            auto const type = entry->kind == NodeKind::Directory ? prot::io::DirentType::Directory
                                                                 : prot::io::DirentType::File;
            if (writer.append({.ino = prot::io::INO_UNKNOWN, .type = type, .name = entry->name}) !=
                Status::Ok) {
                break;
            }
            session.position = entry->next;
            entry = session.node.entry_from(session.position);
        }
        // An empty listing says there is no more, so an entry that does not fit is an error.
        if (writer.written().empty() && entry.is_some()) {
            return {.status = Status::BufferTooSmall};
        }
        return {.status = Status::Ok, .dirents = writer.written()};
    }();
    reply(session.channel,
          prot::io::encode_read_dirents_reply(m_reply_bytes, request->txid, listed));
    return true;
}

auto Server::on_read(Session &session, wire::Message const message) -> bool {
    auto const request = prot::io::decode_read(message);
    if (request.is_err() || session.node.kind() != NodeKind::File) {
        return false;
    }
    auto const result = [&] -> prot::io::ReadReply {
        if (!holds(session.rights, Operations::ReadBytes)) {
            return {.status = Status::AccessDenied};
        }
        auto const payload = prot::io::reply_payload(m_reply_bytes);
        auto const out = payload.first(std::min<u64>(request->count, payload.size()));
        auto const read = session.node.read(session.position, out);
        if (read.is_err()) {
            return {.status = read.unwrap_err()};
        }
        session.position += *read;
        return {.status = Status::Ok, .data = out.first(*read)};
    }();
    reply(session.channel, prot::io::encode_read_reply(m_reply_bytes, request->txid, result));
    return true;
}

auto Server::on_write(Session &session, wire::Message const message) -> bool {
    auto const request = prot::io::decode_write(message);
    if (request.is_err() || session.node.kind() != NodeKind::File) {
        return false;
    }
    auto const result = [&] -> prot::io::WriteReply {
        if (!holds(session.rights, Operations::WriteBytes)) {
            return {.status = Status::AccessDenied};
        }
        auto const written = session.node.write(session.position, request->data);
        if (written.is_err()) {
            return {.status = written.unwrap_err()};
        }
        session.position += *written;
        return {.status = Status::Ok, .actual = static_cast<u32>(*written)};
    }();
    reply(session.channel, prot::io::encode_write_reply(m_reply_bytes, request->txid, result));
    return true;
}

auto Server::on_get_backing_memory(Session const &session, wire::Message const message) -> bool {
    auto const request = prot::io::decode_get_backing_memory(message);
    if (request.is_err()) {
        return false;
    }
    // A file's VMO is as large as the filesystem and does not know where the file ends.
    reply(session.channel, wire::encode_status_reply(m_reply_bytes, prot::io::GET_BACKING_MEMORY,
                                                     request->txid, Status::NotSupported));
    return true;
}
} // namespace memfs
