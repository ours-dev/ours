/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <prot/counters.hpp>

namespace prot::counters {
namespace {
    using ours::Status;
    using ours::Uandle;
    using wire::Message;

    using Encoded = ustl::Result<Message, Status>;

    // The Ok reply: the two handle fields after the status.
    constexpr auto REPLY_COUNTS_OFFSET = usize{20};
    constexpr auto REPLY_NAMES_OFFSET = usize{24};
    constexpr auto REPLY_SIZE = GET_REPLY_SIZE;

    static_assert(wire::STATUS_OFFSET + sizeof(u32) == REPLY_COUNTS_OFFSET);
    static_assert(REPLY_COUNTS_OFFSET + sizeof(u32) == REPLY_NAMES_OFFSET);
    static_assert(REPLY_NAMES_OFFSET + sizeof(u32) == REPLY_SIZE);
    static_assert(REPLY_SIZE > wire::STATUS_FORM_SIZE);
    static_assert(REPLY_SIZE <= wire::MAX_MESSAGE_BYTES);
} // namespace

auto encode_get(std::span<u8> const bytes, GetRequest const &request) -> Encoded {
    auto started = wire::start_request(bytes, wire::HEADER_SIZE, GET, request.txid);
    if (started.is_err()) {
        return ustl::err(started.unwrap_err());
    }
    return ustl::ok(Message{.bytes = started.unwrap(), .handles = {}});
}

auto decode_get(Message const message) -> ustl::Result<GetRequest, Status> {
    // The ordinal is this protocol's own, so another protocol's Get, which is the same bytes with
    // another ordinal, is refused here.
    auto header = wire::decode_request_header(message, GET);
    if (header.is_err()) {
        return ustl::err(header.unwrap_err());
    }
    if (message.bytes.size() != wire::HEADER_SIZE || !message.handles.empty()) {
        return ustl::err(Status::InvArgs);
    }
    return ustl::ok(GetRequest{.txid = header->txid});
}

auto encode_get_reply(std::span<u8> const bytes, std::span<Uandle> const handles, u32 const txid,
                      GetReply const &reply) -> Encoded {
    if (reply.status != Status::Ok) {
        if (reply.counts != Uandle::Invalid || reply.names != Uandle::Invalid) {
            return ustl::err(Status::InvArgs);
        }
        return wire::encode_status_reply(bytes, GET, txid, reply.status);
    }
    // Both or neither: the handles are written into |handles| only once the message is started, so
    // that a refusal leaves the caller's array as it was.
    if (reply.counts == Uandle::Invalid || reply.names == Uandle::Invalid) {
        return ustl::err(Status::InvArgs);
    }
    auto started = wire::start_ok_reply(bytes, REPLY_SIZE, GET, txid);
    if (started.is_err()) {
        return ustl::err(started.unwrap_err());
    }
    auto const message = started.unwrap();
    if (auto const status =
            wire::encode_handle(message, REPLY_COUNTS_OFFSET, handles, 0, reply.counts);
        status != Status::Ok) {
        return ustl::err(status);
    }
    if (auto const status =
            wire::encode_handle(message, REPLY_NAMES_OFFSET, handles, 1, reply.names);
        status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(Message{.bytes = message, .handles = handles.first(2)});
}

auto decode_get_reply(Message const message, u32 const txid) -> ustl::Result<GetReply, Status> {
    auto status = wire::decode_reply_status(message, GET, txid);
    if (status.is_err()) {
        return ustl::err(status.unwrap_err());
    }
    if (status.unwrap() != Status::Ok) {
        return ustl::ok(GetReply{.status = status.unwrap()});
    }
    if (message.bytes.size() != REPLY_SIZE || message.handles.size() != 2) {
        return ustl::err(Status::InvArgs);
    }
    auto counts = wire::decode_handle(message, REPLY_COUNTS_OFFSET, 0);
    if (counts.is_err()) {
        return ustl::err(counts.unwrap_err());
    }
    auto names = wire::decode_handle(message, REPLY_NAMES_OFFSET, 1);
    if (names.is_err()) {
        return ustl::err(names.unwrap_err());
    }
    return ustl::ok(
        GetReply{.status = Status::Ok, .counts = counts.unwrap(), .names = names.unwrap()});
}
} // namespace prot::counters
