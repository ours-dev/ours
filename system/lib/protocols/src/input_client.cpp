/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <prot/input_client.hpp>

#include <array>

#include <fsio/fsio.hpp>
#include <ours/signals.hpp>
#include <ours/syscall.hpp>
#include <ours/vdso.hpp>
#include <wire/wire.hpp>

namespace prot::input {
namespace {
    using ours::Status;
    using ours::Uandle;

    /// A connection has one Read at a time, so any txid tells it apart from none.
    constexpr auto TXID = u32{1};
} // namespace

auto Keyboard::connect() -> ustl::Result<Keyboard, Status> {
    auto connection = Uandle::Invalid;
    auto server = Uandle::Invalid;
    if (auto const status =
            ours::channel_create(ours::ChannelCreateOptions::None, &connection, &server);
        status != Status::Ok) {
        return ustl::err(status);
    }
    // connect() takes the server end whatever it answers.
    if (auto const status = fsio::connect("/svc/ours.input.Keyboard", server);
        status != Status::Ok) {
        auto _ = ours::uandle_close(connection);
        return ustl::err(status);
    }
    return open(connection);
}

auto Keyboard::open(Uandle const connection) -> ustl::Result<Keyboard, Status> {
    auto keyboard = Keyboard{connection};
    if (auto const status = keyboard.ask(); status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(std::move(keyboard));
}

auto Keyboard::operator=(Keyboard &&other) noexcept -> Keyboard & {
    std::swap(m_connection, other.m_connection);
    return *this;
}

Keyboard::~Keyboard() {
    if (m_connection != Uandle::Invalid) {
        auto _ = ours::uandle_close(m_connection);
    }
}

auto Keyboard::ask() -> Status {
    std::array<u8, READ_SIZE> bytes{};
    // The buffer is the message's size and the txid is valid: the encode cannot refuse.
    auto const message = encode_read(bytes, TXID).unwrap();
    return ours::channel_write(m_connection, ours::ChannelWriteOptions::None, message.bytes.data(),
                               static_cast<u32>(message.bytes.size()), nullptr, 0);
}

auto Keyboard::take() -> ustl::Result<ReadReply, Status> {
    std::array<u8, MAX_READ_REPLY_SIZE> bytes{};
    auto num_bytes = u32{0};
    auto num_handles = u32{0};
    // A reply carries no handles: one that does is too big for this read and reads as an error.
    if (auto const status =
            ours::channel_read(m_connection, ours::ChannelReadOptions::None, bytes.data(), nullptr,
                               static_cast<u32>(bytes.size()), 0, &num_bytes, &num_handles);
        status != Status::Ok) {
        return ustl::err(status);
    }
    auto const reply =
        decode_read_reply({.bytes = std::span{bytes}.first(num_bytes), .handles = {}}, TXID);
    if (reply.is_err()) {
        return ustl::err(reply.unwrap_err());
    }
    if (reply->status != Status::Ok) {
        return ustl::err(reply->status);
    }
    if (auto const status = ask(); status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(reply.unwrap());
}
} // namespace prot::input
