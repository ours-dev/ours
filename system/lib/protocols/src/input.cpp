/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <prot/input.hpp>

#include <utility>

namespace prot::input {
namespace {
    using ours::Status;
    using wire::Message;

    constexpr auto LOST_OFFSET = wire::STATUS_OFFSET + 4;
    constexpr auto LENGTH_OFFSET = LOST_OFFSET + 4;
    static_assert(LENGTH_OFFSET + 4 == READ_REPLY_FIXED_SIZE);
} // namespace

auto encode_read(std::span<u8> const bytes, u32 const txid) -> ustl::Result<Message, Status> {
    auto started = wire::start_request(bytes, READ_SIZE, READ, txid);
    if (started.is_err()) {
        return ustl::err(started.unwrap_err());
    }
    return ustl::ok(Message{.bytes = started.unwrap(), .handles = {}});
}

auto decode_read(Message const message) -> ustl::Result<u32, Status> {
    auto const header = wire::decode_request_header(message, READ);
    if (header.is_err()) {
        return ustl::err(header.unwrap_err());
    }
    if (message.bytes.size() != READ_SIZE || !message.handles.empty()) {
        return ustl::err(Status::InvArgs);
    }
    return ustl::ok(header->txid);
}

auto encode_read_reply(std::span<u8> const bytes, u32 const txid,
                       std::span<KeyEvent const> const events, bool const lost)
    -> ustl::Result<Message, Status> {
    if (events.size() > MAX_EVENTS) {
        return ustl::err(Status::OutOfRange);
    }
    auto const length = events.size() * KEY_EVENT_SIZE;
    auto started = wire::start_ok_reply(bytes, READ_REPLY_FIXED_SIZE + length, READ, txid);
    if (started.is_err()) {
        return ustl::err(started.unwrap_err());
    }
    auto const message = started.unwrap();
    wire::store(message, LOST_OFFSET, static_cast<u32>(lost));
    wire::store(message, LENGTH_OFFSET, static_cast<u32>(length));
    auto at = READ_REPLY_FIXED_SIZE;
    for (auto const &event: events) {
        message[at] = event.key;
        message[at + 1] = std::to_underlying(event.modifiers);
        at += KEY_EVENT_SIZE;
    }
    return ustl::ok(Message{.bytes = message, .handles = {}});
}

auto decode_read_reply(Message const message, u32 const txid) -> ustl::Result<ReadReply, Status> {
    auto const status = wire::decode_reply_status(message, READ, txid);
    if (status.is_err()) {
        return ustl::err(status.unwrap_err());
    }
    auto reply = ReadReply{.status = status.unwrap(), .lost = false, .count = 0, .events = {}};
    if (reply.status != Status::Ok) {
        return ustl::ok(reply);
    }
    if (message.bytes.size() < READ_REPLY_FIXED_SIZE || !message.handles.empty()) {
        return ustl::err(Status::InvArgs);
    }
    auto const lost = wire::load<u32>(message.bytes, LOST_OFFSET);
    auto const length = usize{wire::load<u32>(message.bytes, LENGTH_OFFSET)};
    if (lost > 1 || length % KEY_EVENT_SIZE != 0 || length > MAX_EVENTS * KEY_EVENT_SIZE ||
        message.bytes.size() != READ_REPLY_FIXED_SIZE + length) {
        return ustl::err(Status::InvArgs);
    }
    reply.lost = lost == 1;
    reply.count = length / KEY_EVENT_SIZE;
    for (auto i = usize{0}; i < reply.count; ++i) {
        auto const at = READ_REPLY_FIXED_SIZE + i * KEY_EVENT_SIZE;
        reply.events[i] = {.key = message.bytes[at],
                           .modifiers = static_cast<Modifiers>(message.bytes[at + 1])};
    }
    return ustl::ok(reply);
}
} // namespace prot::input
