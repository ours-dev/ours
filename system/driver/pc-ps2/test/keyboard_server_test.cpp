/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <ours/syscall.hpp>
#include <ours/vdso.hpp>

#include <array>

#include "../keyboard_server.hpp"
#include <fake_kernel.hpp>
#include <gtest/gtest.h>
#include <prot/input.hpp>

namespace {
using ours::Status;
using ours::Uandle;
using prot::input::Modifiers;

/// The server on a real Loop over the fake kernel; the test is every client.
class KeyboardServerTest: public ::testing::Test {
  protected:
    static auto make_port() -> Uandle {
        fake::kernel().reset();
        auto port = Uandle::Invalid;
        EXPECT_EQ(fake::kernel().port_create(&port), Status::Ok);
        return port;
    }

    auto connect() -> Uandle {
        auto client = Uandle::Invalid;
        auto server = Uandle::Invalid;
        EXPECT_EQ(fake::kernel().channel_create(&client, &server), Status::Ok);
        static_cast<ioservice::Handler &>(m_server).connect(server);
        return client;
    }

    auto pump() -> void {
        EXPECT_EQ(m_loop.run(ours::Instant{0}), Status::TimeOut);
    }

    auto read(Uandle const client, u32 const txid = 1) -> void {
        std::array<u8, wire::HEADER_SIZE> bytes{};
        auto const message = prot::input::encode_read(bytes, txid).unwrap();
        EXPECT_EQ(fake::kernel().channel_write(client, message.bytes.data(),
                                               static_cast<u32>(message.bytes.size()), nullptr, 0),
                  Status::Ok);
        pump();
    }

    /// A connection that holds the keyboard: its first Read, answered at once, is taken.
    auto hold() -> Uandle {
        auto const client = connect();
        read(client);
        EXPECT_TRUE(take(client).keys().empty());
        return client;
    }

    auto press(char const key) -> void {
        m_server.deliver(key, Modifiers::None);
    }

    static auto replies(Uandle const client) -> usize {
        return fake::kernel().queued_messages(client);
    }

    static auto take(Uandle const client, u32 const txid = 1) -> prot::input::ReadReply {
        std::array<u8, prot::input::MAX_READ_REPLY_SIZE> bytes{};
        auto num_bytes = u32{0};
        auto num_handles = u32{0};
        EXPECT_EQ(fake::kernel().channel_read(client, bytes.data(), nullptr,
                                              static_cast<u32>(bytes.size()), 0, &num_bytes,
                                              &num_handles),
                  Status::Ok);
        auto const reply = prot::input::decode_read_reply(
            {.bytes = std::span{bytes}.first(num_bytes), .handles = {}}, txid);
        EXPECT_TRUE(reply.is_ok());
        return reply.unwrap();
    }

    std::array<loop::Slot, pc_ps2::KeyboardServer::SLOTS> m_slots{};
    loop::Loop m_loop{make_port(), m_slots};
    pc_ps2::KeyboardServer m_server{m_loop};
};

TEST_F(KeyboardServerTest, TheReadThatTakesTheKeyboardIsAnsweredAtOnce) {
    auto const client = connect();
    read(client, 5);
    ASSERT_EQ(replies(client), 1U);
    auto const reply = take(client, 5);
    EXPECT_EQ(reply.status, Status::Ok);
    EXPECT_TRUE(reply.keys().empty());
    EXPECT_FALSE(reply.lost);
}

TEST_F(KeyboardServerTest, AReadWaitsAndTheNextKeyAnswersIt) {
    auto const client = hold();
    read(client, 3);
    EXPECT_EQ(replies(client), 0U);
    press('a');
    ASSERT_EQ(replies(client), 1U);
    auto const reply = take(client, 3);
    ASSERT_EQ(reply.keys().size(), 1U);
    EXPECT_EQ(reply.keys()[0].key, 'a');
    EXPECT_FALSE(reply.lost);
}

TEST_F(KeyboardServerTest, KeysBetweenReadsComeBackTogether) {
    auto const client = hold();
    read(client);
    press('a');
    take(client);
    press('b');
    press('c');
    EXPECT_EQ(replies(client), 0U);
    read(client);
    auto const reply = take(client);
    ASSERT_EQ(reply.keys().size(), 2U);
    EXPECT_EQ(reply.keys()[0].key, 'b');
    EXPECT_EQ(reply.keys()[1].key, 'c');
}

TEST_F(KeyboardServerTest, TheNewestKeyThatDoesNotFitIsLostAndSaidOnce) {
    auto const client = hold();
    read(client);
    press('a');
    take(client);
    for (auto i = usize{0}; i < prot::input::MAX_EVENTS; ++i) {
        press('b');
    }
    press('z');
    read(client);
    auto const full = take(client);
    EXPECT_EQ(full.keys().size(), prot::input::MAX_EVENTS);
    EXPECT_EQ(full.keys().back().key, 'b');
    EXPECT_TRUE(full.lost);

    read(client);
    EXPECT_EQ(replies(client), 0U);
    press('c');
    EXPECT_FALSE(take(client).lost);
}

TEST_F(KeyboardServerTest, AKeyNobodyHoldsIsLoggedAndAHeldOneIsNot) {
    press('a');
    EXPECT_EQ(fake::kernel().debug_writes().size(), 1U);
    auto const client = hold();
    read(client);
    press('s');
    take(client);
    press('t');
    EXPECT_EQ(fake::kernel().debug_writes().size(), 1U);
}

TEST_F(KeyboardServerTest, ASecondConnectionIsToldTheKeyboardIsTaken) {
    auto const holder = hold();
    auto const other = connect();
    read(holder);
    read(other);
    EXPECT_EQ(take(other).status, Status::AlreadyBound);
    EXPECT_FALSE(fake::kernel().peer_closed(other));
    press('a');
    EXPECT_EQ(take(holder).keys().size(), 1U);
    EXPECT_EQ(replies(other), 0U);
}

TEST_F(KeyboardServerTest, ClosingTheHolderGivesTheKeyboardUpAndDropsWhatItDidNotRead) {
    auto const holder = hold();
    read(holder);
    press('a');
    take(holder);
    press('b');
    EXPECT_EQ(fake::kernel().uandle_close(holder), Status::Ok);
    pump();
    auto const next = hold();
    read(next);
    EXPECT_EQ(replies(next), 0U);
    press('c');
    auto const reply = take(next);
    ASSERT_EQ(reply.keys().size(), 1U);
    EXPECT_EQ(reply.keys()[0].key, 'c');
}

TEST_F(KeyboardServerTest, ASecondReadWhileOneWaitsClosesTheConnection) {
    auto const client = hold();
    read(client, 1);
    read(client, 2);
    EXPECT_TRUE(fake::kernel().peer_closed(client));
    auto const next = hold();
    read(next);
    press('a');
    EXPECT_EQ(take(next).keys().size(), 1U);
}

// Without the close from deliver(), the connection would keep its entry until it next sent something.
TEST_F(KeyboardServerTest, AReaderThatCannotBeAnsweredIsClosedAtOnce) {
    auto const client = hold();
    read(client);
    EXPECT_EQ(fake::kernel().uandle_close(client), Status::Ok);
    auto const before = fake::kernel().closed().size();
    press('a');
    EXPECT_EQ(fake::kernel().closed().size(), before + 1);
    pump();
    EXPECT_EQ(fake::kernel().closed().size(), before + 1);
}

TEST_F(KeyboardServerTest, AMalformedMessageClosesTheConnection) {
    auto const client = connect();
    auto const junk = std::array<u8, 4>{};
    EXPECT_EQ(fake::kernel().channel_write(client, junk.data(), 4, nullptr, 0), Status::Ok);
    pump();
    EXPECT_TRUE(fake::kernel().peer_closed(client));
}
} // namespace
