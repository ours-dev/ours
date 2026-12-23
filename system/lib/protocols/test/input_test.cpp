/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <prot/input.hpp>

#include <array>

#include <gtest/gtest.h>

namespace {
using ours::Status;
using prot::input::KeyEvent;
using prot::input::Modifiers;

TEST(InputRead, IsAHeaderThatCarriesItsTxid) {
    std::array<u8, 64> bytes{};
    auto const sent = prot::input::encode_read(bytes, 7);
    ASSERT_TRUE(sent.is_ok());
    EXPECT_EQ(sent.unwrap().bytes.size(), wire::HEADER_SIZE);
    auto const got = prot::input::decode_read(sent.unwrap());
    ASSERT_TRUE(got.is_ok());
    EXPECT_EQ(got.unwrap(), 7U);
}

TEST(InputReadReply, KeepsTheKeysInOrderAndWhetherAnyWereLost) {
    auto const keys = std::array{KeyEvent{.key = 'a', .modifiers = Modifiers::None},
                                 KeyEvent{.key = 'c', .modifiers = Modifiers::Control}};
    std::array<u8, prot::input::MAX_READ_REPLY_SIZE> bytes{};
    auto const sent = prot::input::encode_read_reply(bytes, 7, keys, true);
    ASSERT_TRUE(sent.is_ok());
    EXPECT_EQ(sent.unwrap().bytes.size(), 32U);
    auto const got = prot::input::decode_read_reply(sent.unwrap(), 7);
    ASSERT_TRUE(got.is_ok());
    auto const reply = got.unwrap();
    EXPECT_EQ(reply.status, Status::Ok);
    EXPECT_TRUE(reply.lost);
    ASSERT_EQ(reply.keys().size(), 2U);
    EXPECT_EQ(reply.keys()[0].key, 'a');
    EXPECT_EQ(reply.keys()[1].key, 'c');
    EXPECT_EQ(reply.keys()[1].modifiers, Modifiers::Control);
}

TEST(InputReadReply, CarriesARefusalInTheStatusForm) {
    std::array<u8, 64> bytes{};
    auto const sent = wire::encode_status_reply(bytes, prot::input::READ, 7, Status::AlreadyBound);
    ASSERT_TRUE(sent.is_ok());
    auto const got = prot::input::decode_read_reply(sent.unwrap(), 7);
    ASSERT_TRUE(got.is_ok());
    EXPECT_EQ(got.unwrap().status, Status::AlreadyBound);
    EXPECT_TRUE(got.unwrap().keys().empty());
}

TEST(InputReadReply, IsRefusedWhenItsLengthOrTxidDoesNotMatch) {
    auto const keys = std::array{KeyEvent{.key = 'a', .modifiers = Modifiers::None}};
    std::array<u8, prot::input::MAX_READ_REPLY_SIZE> bytes{};
    auto const sent = prot::input::encode_read_reply(bytes, 7, keys, false).unwrap();
    EXPECT_TRUE(prot::input::decode_read_reply(sent, 8).is_err());
    auto const cut = wire::Message{.bytes = sent.bytes.first(sent.bytes.size() - 1), .handles = {}};
    EXPECT_TRUE(prot::input::decode_read_reply(cut, 7).is_err());
    EXPECT_TRUE(prot::input::decode_read(sent).is_err());
}
} // namespace
