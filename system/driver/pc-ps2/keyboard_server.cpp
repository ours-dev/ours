/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "keyboard_server.hpp"

#include <ours/signals.hpp>
#include <ours/syscall.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <span>
#include <string_view>

#include <ort/debug.hpp>
#include <prot/input.hpp>
#include <wire/wire.hpp>

namespace pc_ps2 {
namespace {
    using ours::Signals;
    using ours::Status;
    using ours::Uandle;

    auto report(std::string_view const what, Status const status) -> void {
        auto _ = ort::debug_line({"pc-ps2: ", what, ": ", ours::to_string(status)});
    }
} // namespace

KeyboardServer::KeyboardServer(loop::Loop &loop) : m_loop{&loop} {}

auto KeyboardServer::deliver(Key const key, Modifiers const modifiers) -> void {
    if (m_holder.is_none()) {
        auto _ = ort::debug_line({"pc-ps2: key ", key.name()});
        return;
    }
    auto const pushed = m_holder->queue.push({.key = key.code(), .modifiers = modifiers});
    if (pushed != KeyQueue::Push::Kept) {
        // Said once per loss, and without the key: it is the holder's.
        if (pushed == KeyQueue::Push::FirstLost) {
            auto _ = ort::debug_line("pc-ps2: the reader fell behind, keys dropped");
        }
        return;
    }
    if (m_holder->pending_txid.is_none()) {
        return;
    }
    auto &client = *m_holder->client;
    if (!reply(*m_holder->pending_txid)) {
        // It lost keys it cannot be told of, and nothing else would close it before it next spoke.
        auto _ = m_loop->close(client.key);
        forget(client);
    }
}

auto KeyboardServer::connect(Uandle const channel) -> void {
    auto const entry = std::ranges::find(m_clients, Uandle::Invalid, &Client::channel);
    if (entry == m_clients.end()) {
        report("cannot take a client", Status::NoResource);
        auto _ = ours::uandle_close(channel);
        return;
    }
    entry->server = this;
    entry->channel = channel;
    auto const added = m_loop->add(channel, Signals::Readable | Signals::PeerClosed, *entry);
    if (added.is_err()) {
        report("cannot wait on a client", added.unwrap_err());
        entry->channel = Uandle::Invalid;
        auto _ = ours::uandle_close(channel);
        return;
    }
    entry->key = added.unwrap();
}

auto KeyboardServer::serve(Client &client, Signals const observed) -> loop::Action {
    auto const close = [this, &client] {
        forget(client);
        return loop::Action::Close;
    };
    if (!(observed & Signals::Readable)) {
        return close();
    }
    // Room for a Read and no more: anything longer, or with a handle, stays in the channel and goes
    // with it.
    std::array<u8, prot::input::READ_SIZE> bytes{};
    auto num_bytes = u32{0};
    auto num_handles = u32{0};
    if (auto const status = ours::channel_read(
            client.channel, ours::ChannelReadOptions::None, bytes.data(), nullptr,
            static_cast<u32>(bytes.size()), 0, &num_bytes, &num_handles);
        status != Status::Ok) {
        return close();
    }
    auto const txid =
        prot::input::decode_read({.bytes = std::span{bytes}.first(num_bytes), .handles = {}});
    if (txid.is_err()) {
        return close();
    }
    auto const action = on_read(client, txid.unwrap());
    if (action == loop::Action::Close) {
        forget(client);
    }
    return action;
}

auto KeyboardServer::on_read(Client &client, u32 const txid) -> loop::Action {
    if (m_holder.is_some() && !holds(client)) {
        std::array<u8, wire::STATUS_FORM_SIZE> bytes{};
        // The buffer is the form's size and the txid was decoded: the encode cannot refuse.
        auto const message =
            wire::encode_status_reply(bytes, prot::input::READ, txid, Status::AlreadyBound)
                .unwrap();
        auto const status = ours::channel_write(client.channel, ours::ChannelWriteOptions::None,
                                                message.bytes.data(),
                                                static_cast<u32>(message.bytes.size()), nullptr, 0);
        return status == Status::Ok ? loop::Action::Rearm : loop::Action::Close;
    }
    if (m_holder.is_none()) {
        // Answered at once, with nothing: only a reply tells the client the keys are now its own.
        m_holder = ustl::some(Holder{.client = &client, .pending_txid = ustl::NONE, .queue = {}});
        return reply(txid) ? loop::Action::Rearm : loop::Action::Close;
    }
    if (m_holder->pending_txid.is_some()) {
        return loop::Action::Close;
    }
    if (m_holder->queue.is_empty()) {
        m_holder->pending_txid = ustl::some(txid);
        return loop::Action::Rearm;
    }
    return reply(txid) ? loop::Action::Rearm : loop::Action::Close;
}

auto KeyboardServer::reply(u32 const txid) -> bool {
    auto &queue = m_holder->queue;
    std::array<u8, prot::input::MAX_READ_REPLY_SIZE> bytes{};
    // The buffer holds the largest reply and no more keys are kept than one carries.
    auto const message =
        prot::input::encode_read_reply(bytes, txid, queue.keys(), queue.lost()).unwrap();
    auto const status = ours::channel_write(m_holder->client->channel,
                                            ours::ChannelWriteOptions::None, message.bytes.data(),
                                            static_cast<u32>(message.bytes.size()), nullptr, 0);
    if (status != Status::Ok) {
        // A reader that is gone needs no line; its PeerClosed is on the way.
        if (status != Status::PeerClosed) {
            report("replying to a Read", status);
        }
        return false;
    }
    m_holder->pending_txid = ustl::NONE;
    queue.clear();
    return true;
}

auto KeyboardServer::forget(Client &client) -> void {
    if (holds(client)) {
        m_holder = ustl::NONE;
    }
    client.channel = Uandle::Invalid;
}

auto KeyboardServer::Client::on_signals(Signals const observed) -> loop::Action {
    return server->serve(*this, observed);
}

auto KeyboardServer::Client::on_rearm_failed(Status const cause) -> void {
    server->forget(*this);
    report("cannot wait on a client again", cause);
}
} // namespace pc_ps2
