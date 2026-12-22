/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// prot::counters' client against a fake provider: the Get on a connection the caller keeps, and
// what each answer reads as. The test plays the provider inside the fixture's pump: when the
// client's wait asks the machine to progress, the pump reads the request off the server end,
// decodes it with the codec's own decoder, and answers per the mode. The cases pin what is new in
// a two-handle reply: both handles coming back alive for the caller, a failure status arriving as
// itself with nothing left open, a malformed reply closing every handle it carried, a reply to
// another protocol's Get caught the same way, and the epitaph and the silent close reading as
// they do for every protocol.
#include <prot/counters_client.hpp>
#include <prot/resource.hpp>

#include <array>
#include <functional>
#include <span>
#include <string_view>

#include "fake_kernel.hpp"
#include <fsio/fsio.hpp>
#include <gtest/gtest.h>
#include <ours/syscall.hpp>
#include <ours/vdso.hpp>
#include <wire/wire.hpp>

// The path overload connects through the process's namespace, whose library does not link on the
// host. Nothing is bound on the host, so a connect finds no use of the protocol, which is what the
// one case that walks it asks for.
auto fsio::connect(std::string_view const /*path*/, ours::Uandle const server) -> ours::Status {
    // |server| is consumed whatever the answer, as the channel write consumes it.
    auto _ = ours::handle_close(server);
    return ours::Status::NotFound;
}

namespace ours {
// NOLINTNEXTLINE(readability-identifier-naming): gtest's customisation point.
auto PrintTo(Status const status, std::ostream *const out) -> void {
    *out << to_string(status);
}
} // namespace ours

// The wait pumps the machine while it waits: the fake kernel's progress is this hook, which the
// fixture points at the provider's answering logic.
static std::function<void()> WAIT_PUMP = [] {};

// The vDSO declaration carries the asm label; the label rides the declarator, not the trailing
// type.
ours::Status ours_object_wait_one(ours::Uandle handle, ours::Signals signals,
                                  ours::Instant deadline,
                                  ours::Signals *observed) __asm__("ours_object_wait_one");
ours::Status ours_object_wait_one(ours::Uandle handle, ours::Signals signals,
                                  ours::Instant deadline, ours::Signals *observed) {
    for (auto spin = u32{0}; spin < 1'000'000; ++spin) {
        WAIT_PUMP();
        // A queued message wins over the peer's death: a survivor holding a last message reads it
        // first, the epitaph case lives on this order.
        if (fake::kernel().queued_messages(handle) != 0 &&
            (signals & ours::Signals::Readable) != ours::Signals::None) {
            *observed = ours::Signals::Readable;
            return ours::Status::Ok;
        }
        if (fake::kernel().peer_closed(handle)) {
            *observed = ours::Signals::PeerClosed;
            return ours::Status::Ok;
        }
    }
    *observed = ours::Signals::None;
    return ours::Status::TimeOut;
}

namespace {
using ours::Status;
using ours::Uandle;

/// One test's provider. Reply hands out two handles, each a fresh pair's end; Failure answers the
/// status form; StrayHandles rides two handles on a reply the client cannot read; WrongProtocol
/// answers with an ours.resource reply, a stray handle riding; HalfReply answers Ok with one
/// handle only; Epitaph closes with the epitaph; OkEpitaph closes saying nothing; Silent closes
/// without answering.
enum class Mode {
    Reply,
    Failure,
    StrayHandles,
    WrongProtocol,
    HalfReply,
    Epitaph,
    OkEpitaph,
    Silent,
};

/// A channel pair, the client end first.
auto channel() -> std::array<Uandle, 2> {
    auto client = Uandle::Invalid;
    auto server = Uandle::Invalid;
    EXPECT_EQ(ours::channel_create(ours::ChannelCreateOptions::None, &client, &server), Status::Ok);
    return {client, server};
}

/// The fixture: a fresh fake kernel, a pair, the pump pointed at the mode.
class CountersClient: public testing::Test {
  protected:
    CountersClient() {
        fake::kernel().reset();
        m_ends = channel();
        WAIT_PUMP = [this] { pump(); };
    }

    ~CountersClient() override {
        WAIT_PUMP = [] {};
    }

    /// One pump step: answer what is queued on the provider's end, per the mode.
    auto pump() -> void {
        if (m_answered || fake::kernel().queued_messages(m_ends[1]) == 0) {
            return;
        }
        m_answered = true;
        auto bytes = std::array<u8, wire::MAX_MESSAGE_BYTES>{};
        auto handles = std::array<Uandle, wire::MAX_MESSAGE_HANDLES>{};
        auto num_bytes = u32{0};
        auto num_handles = u32{0};
        EXPECT_EQ(ours::channel_read(m_ends[1], ours::ChannelReadOptions::None, bytes.data(),
                                     handles.data(), static_cast<u32>(bytes.size()),
                                     static_cast<u32>(handles.size()), &num_bytes, &num_handles),
                  Status::Ok);
        auto const message = wire::Message{.bytes = std::span{bytes}.first(num_bytes),
                                           .handles = std::span{handles}.first(num_handles)};
        auto const request = prot::counters::decode_get(message);
        ASSERT_TRUE(request.is_ok());
        auto const txid = request->txid;

        switch (m_mode) {
            case Mode::Reply: {
                // Each handle is a fresh pair's end, the client's to keep.
                m_counts = channel()[0];
                m_names = channel()[0];
                auto riding = std::array{m_counts, m_names};
                auto const reply = prot::counters::encode_get_reply(
                    m_reply_scratch, riding, txid,
                    {.status = Status::Ok, .counts = m_counts, .names = m_names});
                ASSERT_TRUE(reply.is_ok());
                write_reply(*reply);
                return;
            }
            case Mode::Failure: {
                auto const reply = prot::counters::encode_get_reply(m_reply_scratch, {}, txid,
                                                                    {.status = Status::NotFound});
                ASSERT_TRUE(reply.is_ok());
                write_reply(*reply);
                return;
            }
            case Mode::StrayHandles: {
                // Bytes the client refuses (the header's magic is wrong) with two handles riding
                // for it to close.
                m_stray = channel()[0];
                m_stray_other = channel()[0];
                auto riding = std::array{m_stray, m_stray_other};
                auto garbage = std::array<u8, 32>{};
                garbage.fill(0x5A);
                EXPECT_EQ(ours::channel_write(m_ends[1], ours::ChannelWriteOptions::None,
                                              garbage.data(), static_cast<u32>(garbage.size()),
                                              riding.data(), 2),
                          Status::Ok);
                return;
            }
            case Mode::WrongProtocol: {
                // A well-formed reply to an ours.resource Get: its ordinal is what the client's
                // decoder refuses, the handle closed with it.
                m_stray = channel()[0];
                auto riding = std::array{m_stray};
                auto const reply = prot::resource::encode_get_reply(
                    m_reply_scratch, riding, prot::resource::DEBUG_PROTOCOL, txid,
                    {.status = Status::Ok, .resource = m_stray});
                ASSERT_TRUE(reply.is_ok());
                write_reply(*reply);
                return;
            }
            case Mode::HalfReply: {
                // An Ok reply of the one-handle shape: half a measurement, which the client
                // refuses, closing the handle that came.
                m_stray = channel()[0];
                auto riding = std::array{m_stray};
                auto const reply = prot::resource::encode_get_reply(
                    m_reply_scratch, riding, prot::resource::DEBUG_PROTOCOL, txid,
                    {.status = Status::Ok, .resource = m_stray});
                ASSERT_TRUE(reply.is_ok());
                // The Counters ordinal on the one-handle body.
                wire::store(std::span{m_reply_scratch}, 8, prot::counters::GET.ordinal);
                write_reply(*reply);
                return;
            }
            case Mode::Epitaph:
            case Mode::OkEpitaph: {
                auto epitaph = wire::encode_epitaph(
                    m_reply_scratch, m_mode == Mode::Epitaph ? Status::NotFound : Status::Ok);
                ASSERT_TRUE(epitaph.is_ok());
                EXPECT_EQ(ours::channel_write(m_ends[1], ours::ChannelWriteOptions::None,
                                              epitaph->bytes.data(),
                                              static_cast<u32>(epitaph->bytes.size()), nullptr, 0),
                          Status::Ok);
                EXPECT_EQ(ours::handle_close(m_ends[1]), Status::Ok);
                return;
            }
            case Mode::Silent:
                EXPECT_EQ(ours::handle_close(m_ends[1]), Status::Ok);
                return;
        }
    }

    /// Writes an encoded reply onto the provider's end, back to the client, handles riding it as
    /// its codec attached them.
    auto write_reply(wire::Message const &reply) -> void {
        auto riding = std::array<Uandle, 2>{};
        std::ranges::copy(reply.handles, riding.begin());
        EXPECT_EQ(ours::channel_write(m_ends[1], ours::ChannelWriteOptions::None,
                                      reply.bytes.data(), static_cast<u32>(reply.bytes.size()),
                                      reply.handles.empty() ? nullptr : riding.data(),
                                      static_cast<u32>(reply.handles.size())),
                  Status::Ok);
    }

    std::array<Uandle, 2> m_ends{};
    Mode m_mode = Mode::Reply;
    bool m_answered = false;
    Uandle m_counts = Uandle::Invalid;
    Uandle m_names = Uandle::Invalid;
    Uandle m_stray = Uandle::Invalid;
    Uandle m_stray_other = Uandle::Invalid;
    std::array<u8, wire::MAX_MESSAGE_BYTES> m_reply_scratch{};
};
} // namespace

/// The round trip: both handles come back alive, the counts first.
TEST_F(CountersClient, GetHandsBothHandlesOver) {
    auto const gotten = prot::counters::get(m_ends[0]);
    ASSERT_TRUE(gotten.is_ok());
    EXPECT_EQ(gotten->counts, m_counts);
    EXPECT_EQ(gotten->names, m_names);
    EXPECT_NE(gotten->counts, gotten->names);
    EXPECT_TRUE(fake::kernel().is_open(m_counts));
    EXPECT_TRUE(fake::kernel().is_open(m_names));
}

/// A reply whose status is a failure arrives as itself, no handle with it.
TEST_F(CountersClient, FailureStatusArrivesAsItself) {
    m_mode = Mode::Failure;
    auto const gotten = prot::counters::get(m_ends[0]);
    ASSERT_TRUE(gotten.is_err());
    EXPECT_EQ(gotten.unwrap_err(), Status::NotFound);
}

/// A reply that is not a message, two handles riding it: both are closed and the answer reads
/// InvArgs.
TEST_F(CountersClient, GarbageReplyReadsInvArgsAndClosesBothHandles) {
    m_mode = Mode::StrayHandles;
    auto const gotten = prot::counters::get(m_ends[0]);
    ASSERT_TRUE(gotten.is_err());
    EXPECT_EQ(gotten.unwrap_err(), Status::InvArgs);
    EXPECT_FALSE(fake::kernel().is_open(m_stray));
    EXPECT_FALSE(fake::kernel().is_open(m_stray_other));
}

/// An ours.resource reply, stray handle riding: the ordinal mismatch is what the client's decoder
/// refuses, the handle closed with it.
TEST_F(CountersClient, OtherProtocolsReplyReadsInvArgsAndClosesItsHandle) {
    m_mode = Mode::WrongProtocol;
    auto const gotten = prot::counters::get(m_ends[0]);
    ASSERT_TRUE(gotten.is_err());
    EXPECT_EQ(gotten.unwrap_err(), Status::InvArgs);
    EXPECT_FALSE(fake::kernel().is_open(m_stray));
}

/// An Ok reply with one handle where two belong reads InvArgs and closes the one that came.
TEST_F(CountersClient, HalfAReplyReadsInvArgsAndClosesItsHandle) {
    m_mode = Mode::HalfReply;
    auto const gotten = prot::counters::get(m_ends[0]);
    ASSERT_TRUE(gotten.is_err());
    EXPECT_EQ(gotten.unwrap_err(), Status::InvArgs);
    EXPECT_FALSE(fake::kernel().is_open(m_stray));
}

/// The epitaph a provider closes with stands in for the failure.
TEST_F(CountersClient, EpitaphBecomesTheFailure) {
    m_mode = Mode::Epitaph;
    auto const gotten = prot::counters::get(m_ends[0]);
    ASSERT_TRUE(gotten.is_err());
    EXPECT_EQ(gotten.unwrap_err(), Status::NotFound);
}

/// An Ok epitaph says nothing about why: it reads as the connection closing.
TEST_F(CountersClient, OkEpitaphReadsPeerClosed) {
    m_mode = Mode::OkEpitaph;
    auto const gotten = prot::counters::get(m_ends[0]);
    ASSERT_TRUE(gotten.is_err());
    EXPECT_EQ(gotten.unwrap_err(), Status::PeerClosed);
}

/// A peer gone without a word reads PeerClosed.
TEST_F(CountersClient, SilentCloseReadsPeerClosed) {
    m_mode = Mode::Silent;
    auto const gotten = prot::counters::get(m_ends[0]);
    ASSERT_TRUE(gotten.is_err());
    EXPECT_EQ(gotten.unwrap_err(), Status::PeerClosed);
}

/// The path overload with no use of the protocol in the namespace: the connect refuses, and the
/// refusal is what it answers.
TEST_F(CountersClient, PathGetWithNothingBoundReadsTheRefusal) {
    auto const gotten = prot::counters::get();
    ASSERT_TRUE(gotten.is_err());
    EXPECT_EQ(gotten.unwrap_err(), Status::NotFound);
}
