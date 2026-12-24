/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef PROT_INPUT_HPP
#define PROT_INPUT_HPP 1

#include <array>
#include <span>
#include <string_view>

#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ustl/result.hpp>
#include <ustl/util/enum_bits.hpp>
#include <wire/wire.hpp>

/// ours.input.Keyboard, how a program receives the keys a keyboard driver reads, written by hand on
/// <wire/wire.hpp>.
///
/// A client sends Read on its connection and the driver replies once it has a key to say: the reader
/// sets the pace, and the driver never writes what was not asked for. A client has at most one Read
/// waiting; a second closes the connection. The first Read takes the keyboard and closing the
/// connection gives it up, so a Read on another connection meanwhile is answered AlreadyBound. That
/// first Read is answered at once, with no key: from that reply on, a key typed is the client's.
///
/// Between two Reads the driver keeps up to MAX_EVENTS keys. One that does not fit is dropped, and
/// the next reply says so with `lost`, which therefore means after the last key of that reply.
///
///   Read   two-way   header only
///   reply            u32 status@16, u32 lost@20, u32 length@24, length / 2 of {u8 key,
///                    u8 modifiers} from 28
namespace prot::input {
/// The name a component finds the protocol under in its /svc.
inline constexpr auto KEYBOARD_PROTOCOL = std::string_view{"ours.input.Keyboard"};

inline constexpr auto READ = wire::method("ours.input/Keyboard.Read", wire::MethodKind::TwoWay);

/// The keys the driver keeps between two Reads, and so the most one reply carries.
inline constexpr auto MAX_EVENTS = usize{64};

inline constexpr auto READ_SIZE = wire::HEADER_SIZE;
/// A reply up to its keys, and the bytes each of them takes.
inline constexpr auto READ_REPLY_FIXED_SIZE = usize{28};
inline constexpr auto KEY_EVENT_SIZE = usize{2};
inline constexpr auto MAX_READ_REPLY_SIZE = READ_REPLY_FIXED_SIZE + MAX_EVENTS * KEY_EVENT_SIZE;

/// The keys that type no character, numbered from 0x80, past every character, so that a key's code
/// is one byte whichever kind it is. A code below 0x80 is the printable ASCII character typed, shift
/// already applied.
enum class NamedKey : u8 {
    Enter = 0x80,
    Escape,
    Backspace,
    Tab,
    LeftShift,
    RightShift,
    LeftControl,
    RightControl,
    LeftAlt,
    RightAlt,
    LeftWindows,
    RightWindows,
    Menu,
    CapsLock,
    NumLock,
    ScrollLock,
    F1,
    F2,
    F3,
    F4,
    F5,
    F6,
    F7,
    F8,
    F9,
    F10,
    F11,
    F12,
    PrintScreen,
    Insert,
    Delete,
    Home,
    End,
    PageUp,
    PageDown,
    Up,
    Down,
    Left,
    Right,
    KeypadEnter,
    KeypadDivide,
    KeypadMinus,
    KeypadPlus,
    KeypadPeriod,
    Keypad0,
    Keypad1,
    Keypad2,
    Keypad3,
    Keypad4,
    Keypad5,
    Keypad6,
    Keypad7,
    Keypad8,
    Keypad9,
};

/// What is held down as a key is pressed.
enum class Modifiers : u8 {
    None = 0,
    Shift = 1U << 0,
    Control = 1U << 1,
};
USTL_ENABLE_ENUM_BITMASK(Modifiers);

/// One key press.
struct KeyEvent {
    u8 key;
    Modifiers modifiers;
};

/// What a Read is answered with.
struct ReadReply {
    /// Ok, or why the driver will not serve this connection, and then the rest is empty.
    ours::Status status;
    /// Keys were dropped after the last one here.
    bool lost;
    usize count;
    std::array<KeyEvent, MAX_EVENTS> events;

    /// The keys pressed, in the order pressed.
    [[nodiscard]]
    auto keys() const -> std::span<KeyEvent const> {
        return std::span{events}.first(count);
    }
};

/// Writes the Read |txid| into |bytes|.
///
/// Returns:
///   - Ok: the message.
///   - BufferTooSmall: |bytes| is too short.
///   - InvArgs: a two-way request may not carry |txid|.
[[nodiscard]]
auto encode_read(std::span<u8> bytes, u32 txid) -> ustl::Result<wire::Message, ours::Status>;

/// The txid of a Read.
///
/// Returns:
///   - Ok: the txid.
///   - InvArgs: |message| is not a well-formed Read.
[[nodiscard]]
auto decode_read(wire::Message message) -> ustl::Result<u32, ours::Status>;

/// Writes the Ok reply to the Read |txid| into |bytes|.
///
/// Behavior: a refusal is wire::encode_status_reply()'s to write.
///
/// Returns:
///   - Ok: the message.
///   - OutOfRange: more than MAX_EVENTS keys.
///   - BufferTooSmall: |bytes| is too short.
[[nodiscard]]
auto encode_read_reply(std::span<u8> bytes, u32 txid, std::span<KeyEvent const> events, bool lost)
    -> ustl::Result<wire::Message, ours::Status>;

/// The reply to the Read |txid|.
///
/// Returns:
///   - Ok: the reply, whose own status may be a refusal.
///   - InvArgs: |message| is not a well-formed reply to it.
[[nodiscard]]
auto decode_read_reply(wire::Message message, u32 txid) -> ustl::Result<ReadReply, ours::Status>;
} // namespace prot::input

#endif // #ifndef PROT_INPUT_HPP
