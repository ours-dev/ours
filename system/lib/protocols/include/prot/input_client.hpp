/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef PROT_INPUT_CLIENT_HPP
#define PROT_INPUT_CLIENT_HPP 1

#include <prot/input.hpp>

#include <utility>

#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ustl/result.hpp>

namespace prot::input {
/// A connection to the keyboard with one Read out on it for as long as it lives: asking is not the
/// caller's to do, so it cannot be done twice or forgotten. Closing it, which destroying it does,
/// gives the keyboard up.
class Keyboard final {
  public:
    /// Makes a connection to the keyboard the component was given.
    ///
    /// Behavior: walks /svc/ours.input.Keyboard.
    ///
    /// Returns:
    ///   - Ok: the keyboard, its first Read out.
    ///   - Any other: why the protocol could not be reached.
    [[nodiscard]]
    static auto connect() -> ustl::Result<Keyboard, ours::Status>;

    /// Takes |connection| and asks for the first keys.
    ///
    /// Returns:
    ///   - Ok: the keyboard.
    ///   - Any other: channel_write's answer, |connection| closed.
    [[nodiscard]]
    static auto open(ours::Uandle connection) -> ustl::Result<Keyboard, ours::Status>;

    Keyboard(Keyboard &&other) noexcept
        : m_connection{std::exchange(other.m_connection, ours::Uandle::Invalid)} {}
    auto operator=(Keyboard &&other) noexcept -> Keyboard &;
    Keyboard(Keyboard const &) = delete;
    auto operator=(Keyboard const &) -> Keyboard & = delete;
    ~Keyboard();

    /// The handle to wait on: Readable once take() has a reply to take.
    [[nodiscard]]
    auto channel() const -> ours::Uandle {
        return m_connection;
    }

    /// Takes the reply off a Readable channel() and asks for the next keys.
    ///
    /// Returns:
    ///   - Ok: the reply, the next Read out.
    ///   - AlreadyBound: another connection holds the keyboard.
    ///   - InvArgs: what arrived is not a reply.
    ///   - Any other: why it could not be read or the next Read sent; PeerClosed for a driver gone.
    ///
    /// Post:
    ///   - After an error no reply is coming, so the keyboard is only good for closing.
    [[nodiscard]]
    auto take() -> ustl::Result<ReadReply, ours::Status>;

  private:
    explicit Keyboard(ours::Uandle connection) : m_connection{connection} {}

    [[nodiscard]]
    auto ask() -> ours::Status;

    ours::Uandle m_connection;
};
} // namespace prot::input

#endif // #ifndef PROT_INPUT_CLIENT_HPP
