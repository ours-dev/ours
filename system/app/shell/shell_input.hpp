/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SHELL_INPUT_HPP
#define SHELL_INPUT_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>

#include <ustl/result.hpp>

namespace shell {
/// What is typed at the shell: the serial console's bytes, and the keyboard's keys as the bytes a
/// terminal would send for them.
///
/// The serial console can only be read by blocking, so with a keyboard to wait for as well, a second
/// thread does that read. It reads only when asked, one read at a time, so input not yet taken stays
/// in the kernel's buffer. It makes system calls and nothing else: this program's runtime is written
/// for one thread.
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

    /// Whether the driver has answered that the keys typed come here.
    [[nodiscard]]
    auto holds_keyboard() const -> bool {
        return m_held;
    }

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
    [[nodiscard]]
    auto start_reader(ours::Uandle vma) -> ours::Status;

    [[nodiscard]]
    auto wait_on(ours::Uandle channel, u64 key) -> ours::Status;

    /// Says why the keyboard is gone and closes its connection, leaving serial the only source.
    auto drop_keyboard(ours::Status why) -> void;

    /// The keys of one reply off the keyboard's connection, and the next Read sent.
    [[nodiscard]]
    auto read_keys(std::span<char> bytes) -> ustl::Result<usize, ours::Status>;

    ours::Uandle m_debug_resource;
    /// The three below are valid once open_keyboard() has answered true.
    ours::Uandle m_port = ours::Uandle::Invalid;
    /// The keyboard's connection, one Read out on it at any time.
    ours::Uandle m_keys = ours::Uandle::Invalid;
    /// This end of the channel to the reader: a byte sent asks for one read, whose bytes come back.
    ours::Uandle m_serial = ours::Uandle::Invalid;
    /// Whether the reader owes an answer.
    bool m_asked = false;
    /// Whether a reply has come and the next Read is out.
    bool m_held = false;
};
} // namespace shell

#endif // #ifndef SHELL_INPUT_HPP
