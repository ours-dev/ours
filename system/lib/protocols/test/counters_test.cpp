/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The ours.boot.Counters codec (<prot/counters.hpp>): the Get and its reply, which carries two
// handles, are encoded, decoded back, and then broken on purpose, one malformed form at a time,
// and the ours.resource Gets and the Counters Get are refused by each other's decoders.
#include <prot/counters.hpp>
#include <prot/resource.hpp>

#include <array>
#include <span>
#include <vector>

#include <gtest/gtest.h>
#include <wire/wire.hpp>

namespace {
using ours::Status;
using ours::Uandle;
using prot::counters::GetReply;
using prot::counters::GetRequest;
using wire::Message;

constexpr auto FILL = u8{0xCC};
constexpr auto COUNTS = Uandle{0x1003};
constexpr auto NAMES = Uandle{0x2007};

/// The Ok reply's fields: the status at 16, then the counts' handle field and the names'.
constexpr auto COUNTS_OFFSET = usize{20};
constexpr auto NAMES_OFFSET = usize{24};
constexpr auto REPLY_SIZE = usize{28};

/// Room for one message, starting dirty so that a byte the encoder forgot shows.
struct Buffer {
    std::vector<u8> bytes = std::vector<u8>(wire::MAX_MESSAGE_BYTES, FILL);
    std::array<Uandle, wire::MAX_MESSAGE_HANDLES> handles{};
};

/// A message copied out of the buffer it was encoded in, so that a test can break it.
struct Owned {
    std::vector<u8> bytes;
    std::vector<Uandle> handles;

    explicit Owned(Message const message)
        : bytes(message.bytes.begin(), message.bytes.end())
        , handles(message.handles.begin(), message.handles.end()) {}

    [[nodiscard]]
    auto view() const -> Message {
        return Message{.bytes = bytes, .handles = handles};
    }

    [[nodiscard]]
    auto cut(usize const size) const -> Message {
        return Message{.bytes = std::span{bytes}.first(size), .handles = handles};
    }

    auto set_u32(usize const offset, u32 const value) -> void {
        wire::store(std::span{bytes}, offset, value);
    }
};

auto owned(ustl::Result<Message, Status> const &encoded) -> Owned {
    EXPECT_TRUE(encoded.is_ok());
    return Owned(encoded.unwrap());
}

TEST(OursBootCounters, Names) {
    EXPECT_EQ(prot::counters::NAME, "ours.boot.Counters");
    EXPECT_EQ(prot::counters::GET.selector, "ours.boot/Counters.Get");
    EXPECT_EQ(prot::counters::GET.kind, wire::MethodKind::TwoWay);
}

TEST(OursBootCountersGet, RoundTrip) {
    Buffer buffer;
    auto const message = owned(prot::counters::encode_get(buffer.bytes, GetRequest{.txid = 9}));
    EXPECT_EQ(message.bytes.size(), wire::HEADER_SIZE);
    EXPECT_TRUE(message.handles.empty());

    auto const header = wire::decode_header(message.bytes, wire::Direction::ToServer);
    ASSERT_TRUE(header.is_ok());
    EXPECT_EQ(header->ordinal, prot::counters::GET.ordinal);

    auto const decoded = prot::counters::decode_get(message.view());
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded->txid, 9u);
}

TEST(OursBootCountersGet, Refusals) {
    Buffer buffer;
    EXPECT_EQ(prot::counters::encode_get(buffer.bytes, GetRequest{.txid = 0}).unwrap_err(),
              Status::InvArgs);
    EXPECT_EQ(prot::counters::encode_get(std::span{buffer.bytes}.first(15), GetRequest{.txid = 9})
                  .unwrap_err(),
              Status::BufferTooSmall);

    auto const good = owned(prot::counters::encode_get(buffer.bytes, GetRequest{.txid = 9}));
    auto refused = [](Message const message) {
        auto const decoded = prot::counters::decode_get(message);
        return decoded.is_err() && decoded.unwrap_err() == Status::InvArgs;
    };
    // Exactly the header, no handles, a txid, this method, toward the server.
    auto longer = good;
    longer.bytes.push_back(0);
    EXPECT_TRUE(refused(longer.view()));
    EXPECT_TRUE(refused(good.cut(15)));
    auto with_handle = good;
    with_handle.handles.push_back(COUNTS);
    EXPECT_TRUE(refused(with_handle.view()));
    auto no_txid = good;
    no_txid.set_u32(0, 0);
    EXPECT_TRUE(refused(no_txid.view()));
    auto other = good;
    wire::store(std::span{other.bytes}, 8, u64{0x1234});
    EXPECT_TRUE(refused(other.view()));
    auto reply = good;
    reply.bytes[4] = static_cast<u8>(wire::Direction::ToClient);
    EXPECT_TRUE(refused(reply.view()));
}

TEST(OursBootCountersGetReply, RoundTrip) {
    Buffer buffer;
    auto const ok = owned(prot::counters::encode_get_reply(
        buffer.bytes, buffer.handles, 9,
        GetReply{.status = Status::Ok, .counts = COUNTS, .names = NAMES}));
    EXPECT_EQ(ok.bytes.size(), REPLY_SIZE);
    ASSERT_EQ(ok.handles.size(), 2u);
    EXPECT_EQ(ok.handles[0], COUNTS);
    EXPECT_EQ(ok.handles[1], NAMES);
    EXPECT_EQ(wire::load<u32>(ok.bytes, COUNTS_OFFSET), wire::HANDLE_PRESENT);
    EXPECT_EQ(wire::load<u32>(ok.bytes, NAMES_OFFSET), wire::HANDLE_PRESENT);
    auto const decoded_ok = prot::counters::decode_get_reply(ok.view(), 9);
    ASSERT_TRUE(decoded_ok.is_ok());
    EXPECT_EQ(decoded_ok->status, Status::Ok);
    EXPECT_EQ(decoded_ok->counts, COUNTS);
    EXPECT_EQ(decoded_ok->names, NAMES);

    Buffer failed_buffer;
    auto const failed = owned(prot::counters::encode_get_reply(
        failed_buffer.bytes, failed_buffer.handles, 9, GetReply{.status = Status::BadHandle}));
    EXPECT_TRUE(failed.handles.empty());
    auto const decoded_failed = prot::counters::decode_get_reply(failed.view(), 9);
    ASSERT_TRUE(decoded_failed.is_ok());
    EXPECT_EQ(decoded_failed->status, Status::BadHandle);
    EXPECT_EQ(decoded_failed->counts, Uandle::Invalid);
    EXPECT_EQ(decoded_failed->names, Uandle::Invalid);
}

TEST(OursBootCountersGetReply, Refusals) {
    Buffer buffer;
    // A failure carries no handle, and an Ok reply carries both: a root that holds one of the two
    // would hand out half a measurement.
    EXPECT_EQ(
        prot::counters::encode_get_reply(buffer.bytes, buffer.handles, 9,
                                         GetReply{.status = Status::NoResource, .counts = COUNTS})
            .unwrap_err(),
        Status::InvArgs);
    EXPECT_EQ(prot::counters::encode_get_reply(buffer.bytes, buffer.handles, 9,
                                               GetReply{.status = Status::Ok, .counts = COUNTS})
                  .unwrap_err(),
              Status::InvArgs);
    EXPECT_EQ(prot::counters::encode_get_reply(buffer.bytes, buffer.handles, 9,
                                               GetReply{.status = Status::Ok, .names = NAMES})
                  .unwrap_err(),
              Status::InvArgs);
    EXPECT_EQ(prot::counters::encode_get_reply(buffer.bytes, buffer.handles, 9,
                                               GetReply{.status = Status::Ok})
                  .unwrap_err(),
              Status::InvArgs);

    auto const good = owned(prot::counters::encode_get_reply(
        buffer.bytes, buffer.handles, 9,
        GetReply{.status = Status::Ok, .counts = COUNTS, .names = NAMES}));
    auto refused = [](Message const message, u32 const txid) {
        auto const decoded = prot::counters::decode_get_reply(message, txid);
        return decoded.is_err() && decoded.unwrap_err() == Status::InvArgs;
    };
    EXPECT_TRUE(refused(good.view(), 8));
    auto no_handles = good;
    no_handles.handles.clear();
    EXPECT_TRUE(refused(no_handles.view(), 9));
    auto one_handle = good;
    one_handle.handles.pop_back();
    EXPECT_TRUE(refused(one_handle.view(), 9));
    auto three_handles = good;
    three_handles.handles.push_back(COUNTS);
    EXPECT_TRUE(refused(three_handles.view(), 9));
    auto counts_absent = good;
    counts_absent.set_u32(COUNTS_OFFSET, 0);
    EXPECT_TRUE(refused(counts_absent.view(), 9));
    auto names_absent = good;
    names_absent.set_u32(NAMES_OFFSET, 0);
    EXPECT_TRUE(refused(names_absent.view(), 9));
    auto invalid = good;
    invalid.handles[1] = Uandle::Invalid;
    EXPECT_TRUE(refused(invalid.view(), 9));
    EXPECT_TRUE(refused(good.cut(REPLY_SIZE - 1), 9));
    auto longer = good;
    longer.bytes.push_back(0);
    EXPECT_TRUE(refused(longer.view(), 9));
    auto failure_with_handles = good;
    failure_with_handles.set_u32(16, static_cast<u32>(Status::NoResource));
    EXPECT_TRUE(refused(failure_with_handles.view(), 9));
}

// A connection speaks exactly one protocol: the Counters server refuses an ours.resource Get and
// a client refuses an ours.resource reply. Without this, a root that bound a connection to the
// wrong server would hand out the wrong thing.
TEST(OursBootCounters, ResourceProtocolsAreRefused) {
    constexpr auto RESOURCES = std::array{
        prot::resource::DEBUG_PROTOCOL,    prot::resource::IRQ_PROTOCOL,
        prot::resource::IOPORT_PROTOCOL,   prot::resource::MMIO_PROTOCOL,
        prot::resource::IOMMU_PROTOCOL,    prot::resource::SAMPLING_PROTOCOL,
        prot::resource::ROOT_JOB_PROTOCOL, prot::resource::ACPI_PROTOCOL,
    };
    for (auto const &resource: RESOURCES) {
        SCOPED_TRACE(resource.name);
        EXPECT_NE(resource.get.ordinal, prot::counters::GET.ordinal);

        Buffer request_buffer;
        auto const request = owned(prot::resource::encode_get(
            request_buffer.bytes, resource, prot::resource::GetRequest{.txid = 9}));
        auto const decoded = prot::counters::decode_get(request.view());
        ASSERT_TRUE(decoded.is_err());
        EXPECT_EQ(decoded.unwrap_err(), Status::InvArgs);

        Buffer counters_request_buffer;
        auto const counters_request =
            owned(prot::counters::encode_get(counters_request_buffer.bytes, GetRequest{.txid = 9}));
        auto const decoded_by_resource =
            prot::resource::decode_get(counters_request.view(), resource);
        ASSERT_TRUE(decoded_by_resource.is_err());
        EXPECT_EQ(decoded_by_resource.unwrap_err(), Status::InvArgs);

        Buffer reply_buffer;
        auto const reply = owned(prot::resource::encode_get_reply(
            reply_buffer.bytes, reply_buffer.handles, resource, 9,
            prot::resource::GetReply{.status = Status::Ok, .resource = COUNTS}));
        auto const decoded_reply = prot::counters::decode_get_reply(reply.view(), 9);
        ASSERT_TRUE(decoded_reply.is_err());
        EXPECT_EQ(decoded_reply.unwrap_err(), Status::InvArgs);
    }
}
} // namespace
