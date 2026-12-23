/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SHELL_INPUT_HPP
#define SHELL_INPUT_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>

#include <prot/input_client.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace shell {
/// The serial console read by a second thread, since the console can only be read by blocking. It
/// reads only when asked, one read at a time, so input not yet taken stays in the kernel's buffer.
/// The thread makes system calls and nothing else: this program's runtime is written for one thread.
class SerialReader final {
  public:
    SerialReader() = default;
    SerialReader(SerialReader const &) = delete;
    auto operator=(SerialReader const &) -> SerialReader & = delete;

    /// Starts the thread, its stack mapped in |vma|; what it reads with |debug_resource| is waited
    /// for on |port| under |key|.
    ///
    /// Returns:
    ///   - Ok: started.
    ///   - Any other: why the channel, the stack or the thread could not be made.
    [[nodiscard]]
    auto start(ours::Uandle vma, ours::Uandle debug_resource, ours::Uandle port, u64 key)
        -> ours::Status;

    /// Whether a read is out, so that its bytes are still to be taken.
    [[nodiscard]]
    auto is_asked() const -> bool {
        return m_asked;
    }

    /// Asks for one read, unless one is out already.
    ///
    /// Returns:
    ///   - Ok: one is out.
    ///   - Any other: channel_write's answer.
    [[nodiscard]]
    auto ask() -> ours::Status;

    /// Takes what the read asked for brought, after its packet.
    ///
    /// Returns:
    ///   - Ok: how many bytes, and no read is out.
    ///   - Any other: why they could not be taken; PeerClosed for a thread that ended.
    [[nodiscard]]
    auto take(std::span<char> bytes) -> ustl::Result<usize, ours::Status>;

  private:
    [[nodiscard]]
    auto wait() -> ours::Status;

    /// This end of the channel to the thread: a byte sent asks for one read, whose bytes come back.
    ours::Uandle m_channel = ours::Uandle::Invalid;
    ours::Uandle m_port = ours::Uandle::Invalid;
    u64 m_key = 0;
    bool m_asked = false;
};

/// What is typed at the shell: the serial console's bytes, and the keyboard's keys as the bytes a
/// terminal would send for them.
class Input final {
  public:
    /// Serial alone, read with |debug_resource|.
    explicit Input(ours::Uandle debug_resource) : m_debug_resource{debug_resource} {}

    Input(Input const &) = delete;
    auto operator=(Input const &) -> Input & = delete;

    /// Whether the keyboard became a second source, with the reader's stack mapped in |vma|.
    ///
    /// Behavior: on false serial stays the only source.
    ///
    /// Pre:
    ///   - Called once.
    [[nodiscard]]
    auto open_keyboard(ours::Uandle vma) -> bool;

    /// Whether the driver has just answered that the keys typed come here: true once.
    [[nodiscard]]
    auto take_keyboard_ready() -> bool;

    /// Blocks until something is typed and copies it into |bytes|.
    ///
    /// Returns:
    ///   - Ok: how many bytes, 0 for a key that types nothing.
    ///   - Any other: why neither source could be waited on or read.
    ///
    /// Pre:
    ///   - |bytes| holds at least MAX_DEBUG_READ.
    [[nodiscard]]
    auto read(std::span<char> bytes) -> ustl::Result<usize, ours::Status>;

  private:
    /// Whether the keyboard's first reply is still to come, is to be told of, or has been.
    enum class Ready : u8 {
        Awaited,
        Untold,
        Told,
    };

    [[nodiscard]]
    auto wait_for_keys() -> ours::Status;

    /// The keys of one reply off the keyboard.
    [[nodiscard]]
    auto read_keys(std::span<char> bytes) -> ustl::Result<usize, ours::Status>;

    /// Says why the keyboard is gone and closes it, leaving serial the only source.
    auto drop_keyboard(ours::Status why) -> void;

    ours::Uandle m_debug_resource;
    /// Made with the keyboard, and Invalid until then: one source needs no port.
    ours::Uandle m_port = ours::Uandle::Invalid;
    ustl::Option<prot::input::Keyboard> m_keyboard;
    SerialReader m_serial;
    Ready m_ready = Ready::Awaited;
};
} // namespace shell

#endif // #ifndef SHELL_INPUT_HPP
