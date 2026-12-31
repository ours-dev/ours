/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_FILE_HPP
#define APP_FILE_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>
#include <string_view>
#include <utility>

#include <prot/io.hpp>
#include <ustl/result.hpp>

namespace app {
/// A connection to a file, closed when it goes. Move-only.
class File final {
  public:
    /// Opens |path| with |flags|, as a file.
    ///
    /// Behavior: it does not wait for the server, so what is wrong with the open is what the first
    /// call on the file answers.
    ///
    /// Returns:
    ///   - What fsio::open() answers on this side.
    [[nodiscard]]
    static auto open(std::string_view path, prot::io::Flags flags)
        -> ustl::Result<File, ours::Status>;

    File(File &&other) noexcept : m_handle(std::exchange(other.m_handle, ours::Uandle::Invalid)) {}

    /// |other| closes what this one had.
    auto operator=(File &&other) noexcept -> File & {
        std::swap(m_handle, other.m_handle);
        return *this;
    }

    File(File const &) = delete;
    auto operator=(File const &) -> File & = delete;
    ~File();

    [[nodiscard]]
    auto handle() const -> ours::Uandle {
        return m_handle;
    }

    /// Closes the file and waits for the server to say how that went.
    ///
    /// Returns:
    ///   - What fsio::close() answers: for a file nothing else was asked of, also what is wrong
    ///     with the open.
    ///
    /// Pre:
    ///   - The file is open: neither closed nor moved from.
    [[nodiscard]]
    auto close() -> ours::Status;

  private:
    explicit File(ours::Uandle const handle) : m_handle(handle) {}

    ours::Uandle m_handle;
};

/// Whether |path| is a directory, read through |page|: whether it can be listed.
///
/// Behavior: a path that cannot is taken for a file, for the caller to try, so whatever is wrong
/// with it is said by the calls that need it.
///
/// Pre:
///   - |page| has room for a whole reply, prot::io::MAX_BUF bytes.
[[nodiscard]]
auto is_directory(std::string_view path, std::span<u8> page) -> bool;

/// Reads |file| from where it is to its end into |out|, and returns how many bytes that was.
///
/// Returns:
///   - BufferTooSmall: the file goes on past |out|, which holds what came before.
///   - What fsio::read() answers when it fails.
[[nodiscard]]
auto read_all(ours::Uandle file, std::span<u8> out) -> ustl::Result<usize, ours::Status>;

/// Reads |file| from where it is until |out| is full or the file ends, and returns how many bytes
/// that was: fewer than |out| has only at the end.
///
/// Behavior: an empty |out| asks for nothing, and so finds out whether |file| can be read.
///
/// Returns:
///   - What fsio::read() answers when it fails.
[[nodiscard]]
auto read_block(ours::Uandle file, std::span<u8> out) -> ustl::Result<usize, ours::Status>;

/// Writes all of |bytes| to |file| from where it is.
///
/// Returns:
///   - NoSpace: the server took fewer than all of them.
///   - What fsio::write() answers when it fails.
///
/// Post:
///   - After a failure, some of |bytes| from the front may be in the file.
[[nodiscard]]
auto write_all(ours::Uandle file, std::span<u8 const> bytes) -> ours::Status;
} // namespace app

#endif // #ifndef APP_FILE_HPP
