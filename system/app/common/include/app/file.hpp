/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_FILE_HPP
#define APP_FILE_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>

#include <ustl/result.hpp>

namespace app {
/// Reads |file| from where it is to its end into |out|, and returns how many bytes that was.
///
/// Returns:
///   - BufferTooSmall: the file goes on past |out|, which holds what came before.
///   - What fsio::read() answers when it fails.
[[nodiscard]]
auto read_all(ours::Uandle file, std::span<u8> out) -> ustl::Result<usize, ours::Status>;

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
