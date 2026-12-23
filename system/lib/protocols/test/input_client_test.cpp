/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <prot/input_client.hpp>

#include <array>
#include <utility>

#include <fake_kernel.hpp>
#include <fsio/fsio.hpp>
#include <gtest/gtest.h>

/// The walk to /svc is fsio's; these tests open a connection of their own instead.
auto fsio::connect(std::string_view const /*path*/, ours::Uandle const server) -> ours::Status {
    auto _ = fake::kernel().handle_close(server);
    return ours::Status::NotFound;
}

namespace {
using ours::Status;
using ours::Uandle;
using prot::input::Keyboard;
using prot::input::KeyEvent;
using prot::input::Modifiers;

/// The client over the fake kernel; the test is the driver, at the other end of the connection.
class KeyboardClientTest: public ::testing::Test {
  protected:
    auto SetUp() -> void override {
        fake::kernel().reset();
        ASSERT_EQ(fake::kernel().channel_create(&m_client, &m_driver), Status::Ok);
    }

    /// Takes one Read off the driver's end and answers its txid.
    auto take_read() -> u32 {
        std::array<u8, prot::input::READ_SIZE> bytes{};
        auto num_bytes = u32{0};
        auto num_handles = u32{0};
        EXPECT_EQ(fake::kernel().channel_read(m_driver, bytes.data(), nullptr,
                                              static_cast<u32>(bytes.size()), 0, &num_bytes,
                                              &num_handles),
                  Status::Ok);
        return prot::input::decode_read({.bytes = std::span{bytes}.first(num_bytes), .handles = {}})
            .unwrap();
    }

    auto send(wire::Message const message) -> void {
        EXPECT_EQ(fake::kernel().channel_write(m_driver, message.bytes.data(),
                                               static_cast<u32>(message.bytes.size()), nullptr, 0),
                  Status::Ok);
    }

    auto reply_key(u32 const txid, char const key) -> void {
        auto const keys =
            std::array{KeyEvent{.key = static_cast<u8>(key), .modifiers = Modifiers::None}};
        std::array<u8, prot::input::MAX_READ_REPLY_SIZE> bytes{};
        send(prot::input::encode_read_reply(bytes, txid, keys, false).unwrap());
    }

    Uandle m_client = Uandle::Invalid;
    Uandle m_driver = Uandle::Invalid;
};

TEST_F(KeyboardClientTest, OneReadIsOutAfterOpeningAndAfterEveryTake) {
    auto keyboard = Keyboard::open(m_client);
    ASSERT_TRUE(keyboard.is_ok());
    auto owned = std::move(keyboard).unwrap();
    EXPECT_EQ(fake::kernel().queued_messages(m_driver), 1U);

    reply_key(take_read(), 'a');
    auto const reply = owned.take();
    ASSERT_TRUE(reply.is_ok());
    ASSERT_EQ(reply.unwrap().keys().size(), 1U);
    EXPECT_EQ(reply.unwrap().keys()[0].key, 'a');
    EXPECT_EQ(fake::kernel().queued_messages(m_driver), 1U);
}

TEST_F(KeyboardClientTest, TheConnectionClosesWithItsOwner) {
    {
        auto keyboard = Keyboard::open(m_client);
        ASSERT_TRUE(keyboard.is_ok());
        auto const owned = std::move(keyboard).unwrap();
        EXPECT_TRUE(fake::kernel().is_open(m_client));
    }
    EXPECT_FALSE(fake::kernel().is_open(m_client));
}

TEST_F(KeyboardClientTest, ARefusalIsAnError) {
    auto owned = Keyboard::open(m_client).unwrap();
    std::array<u8, wire::STATUS_FORM_SIZE> bytes{};
    send(wire::encode_status_reply(bytes, prot::input::READ, take_read(), Status::AlreadyBound)
             .unwrap());
    auto const reply = owned.take();
    ASSERT_TRUE(reply.is_err());
    EXPECT_EQ(reply.unwrap_err(), Status::AlreadyBound);
}

TEST_F(KeyboardClientTest, AKeyboardThatCannotBeReachedIsAnError) {
    auto const keyboard = Keyboard::connect();
    ASSERT_TRUE(keyboard.is_err());
    EXPECT_EQ(keyboard.unwrap_err(), Status::NotFound);
}

TEST_F(KeyboardClientTest, ATakeThatCannotAskAgainFails) {
    auto owned = Keyboard::open(m_client).unwrap();
    reply_key(take_read(), 'a');
    EXPECT_EQ(fake::kernel().handle_close(m_driver), Status::Ok);
    auto const reply = owned.take();
    ASSERT_TRUE(reply.is_err());
    EXPECT_EQ(reply.unwrap_err(), Status::PeerClosed);
}
} // namespace
