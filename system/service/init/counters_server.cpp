/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "counters_server.hpp"

#include <ours/rights.hpp>
#include <ours/syscall.hpp>
#include <ours/vdso.hpp>

#include <array>
#include <span>

#include <ort/debug.hpp>

namespace init {
namespace {
    using ours::Signals;
    using ours::Status;
    using ours::Uandle;

    /// What a connection's slot waits for: a message, or the client gone.
    constexpr auto CONNECTION_SIGNALS = Signals::Readable | Signals::PeerClosed;

    /// Closes every handle of |handles| that is one: the ones a dropped message carried, or a
    /// reply that could not be made, which nothing took.
    auto close_all(std::span<Uandle const> const handles) -> void {
        for (auto const handle: handles) {
            if (handle == Uandle::Invalid) {
                continue;
            }
            // Each was this process's; nothing can be done about a close that fails.
            auto _ = ours::handle_close(handle);
        }
    }
} // namespace

CountersServer::CountersServer(Storage &storage, loop::Loop &loop, Uandle const counts,
                               Uandle const names)
    : m_storage(&storage), m_loop(&loop), m_counts(counts), m_names(names) {}

auto CountersConnection::on_signals(Signals const observed) -> loop::Action {
    return m_server->handle(*this, observed);
}

auto CountersConnection::on_rearm_failed(Status const cause) -> void {
    m_server->rearm_failed(*this, cause);
}

auto CountersServer::bind(Uandle const channel) -> Status {
    for (auto &connection: m_storage->connections) {
        if (connection.m_channel != Uandle::Invalid) {
            continue;
        }
        connection.m_server = this;
        connection.m_channel = channel;
        auto const added = m_loop->add(channel, CONNECTION_SIGNALS, connection);
        if (added.is_err()) {
            connection.m_channel = Uandle::Invalid;
            return added.unwrap_err();
        }
        return Status::Ok;
    }
    return Status::NoResource;
}

auto CountersServer::rearm_failed(CountersConnection &connection, Status const cause) -> void {
    // The entry is free as handle()'s release makes it, so that bind() hands it out again; the Loop
    // has already closed the channel, so nothing is closed here.
    connection.m_channel = Uandle::Invalid;
    auto _ = ort::debug_line({"init: ", prot::counters::NAME,
                              " cannot wait on a client again: ", ours::to_string(cause)});
}

auto CountersServer::handle(CountersConnection &connection, Signals const observed)
    -> loop::Action {
    // The entry is free again once its slot closes; the slot closes the channel (I3).
    auto const release = [&connection] {
        connection.m_channel = Uandle::Invalid;
        return loop::Action::Close;
    };
    if (!(observed & Signals::Readable)) {
        return release();
    }

    // One message per on_signals(), then re-arm (I4).
    auto &storage = *m_storage;
    auto num_bytes = u32{0};
    auto num_handles = u32{0};
    if (auto const read = ours::channel_read(
            connection.m_channel, ours::ChannelReadOptions::None, storage.request_bytes.data(),
            storage.request_handles.data(), static_cast<u32>(storage.request_bytes.size()),
            static_cast<u32>(storage.request_handles.size()), &num_bytes, &num_handles);
        read != Status::Ok) {
        return release();
    }
    auto const message = wire::Message{
        .bytes = std::span{storage.request_bytes}.first(num_bytes),
        .handles = std::span{storage.request_handles}.first(num_handles),
    };

    // The protocol is closed, with one method: anything but a well-formed Get of it -- a reply,
    // another ordinal, an ours.resource Get, a Get with handles -- closes the connection without an
    // epitaph, and every handle it brought.
    auto const request = prot::counters::decode_get(message);
    if (request.is_err()) {
        close_all(message.handles);
        return release();
    }

    // A duplicate of each of the root's VMOs, new ones for every Get, both or neither: a holder of
    // one alone would hold nothing to read. When either cannot be duplicated -- the root was
    // started without it, say -- the reply's status says why.
    auto counts = Uandle::Invalid;
    auto names = Uandle::Invalid;
    auto reply = prot::counters::GetReply{.status = Status::Ok};
    if (auto const status = ours::handle_duplicate(m_counts, ours::Rights::SameRights, &counts);
        status != Status::Ok) {
        reply.status = status;
    } else if (auto const status =
                   ours::handle_duplicate(m_names, ours::Rights::SameRights, &names);
               status != Status::Ok) {
        reply.status = status;
        auto _ = ours::handle_close(counts);
        counts = Uandle::Invalid;
    } else {
        reply.counts = counts;
        reply.names = names;
    }
    auto const encoded = prot::counters::encode_get_reply(
        storage.reply_bytes, storage.reply_handles, request->txid, reply);
    if (encoded.is_err()) {
        // Cannot happen: the txid passed the decoder, and the buffers hold either form. Were it
        // to, the client would wait for good.
        close_all(std::array{counts, names});
        return release();
    }
    auto const answer = encoded.unwrap();
    // The handles go with the reply, whatever the write answers.
    if (auto const written =
            ours::channel_write(connection.m_channel, ours::ChannelWriteOptions::None,
                                answer.bytes.data(), static_cast<u32>(answer.bytes.size()),
                                answer.handles.data(), static_cast<u32>(answer.handles.size()));
        written != Status::Ok) {
        // I1: the client would wait for an answer that never comes.
        auto _ = ort::debug_line({"init: ", prot::counters::NAME,
                                  " cannot answer a client: ", ours::to_string(written)});
        return release();
    }
    return loop::Action::Rearm;
}
} // namespace init
