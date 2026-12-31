/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef LZ4_FILES_HPP
#define LZ4_FILES_HPP 1

#include <ours/types.hpp>

#include <span>

#include "run.hpp"
#include <app/file.hpp>
#include <app/path.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace lz4 {
/// The file a run reads, from its start on, whose failures are the run's.
class Input final {
  public:
    /// The file at |path|, which outlives this object and is opened by the first read().
    explicit Input(app::Path const &path) : m_path(path) {}

    /// Reads the next bytes into |memory|, and returns them: fewer than |memory| has only at the
    /// file's end.
    ///
    /// Returns:
    ///   - What opening or reading the file answers when it fails.
    [[nodiscard]]
    auto read(std::span<u8> memory) -> ustl::Result<std::span<u8 const>, Outcome::Failure>;

    /// How many bytes have been read.
    [[nodiscard]]
    auto size() const -> u64 {
        return m_size;
    }

  private:
    app::Path const &m_path;
    ustl::Option<app::File> m_file{};
    u64 m_size = 0;
};

/// The file a run writes, from its start on, whose failures are the run's.
class Output final {
  public:
    /// The file at |path|, which outlives this object and is as it was until the first write() or
    /// finish() makes or empties it.
    explicit Output(app::Path const &path) : m_path(path) {}

    /// Writes all of |bytes| after what has been written, and returns what went wrong.
    [[nodiscard]]
    auto write(std::span<u8 const> bytes) -> ustl::Option<Outcome::Failure>;

    /// Closes the file, and returns what went wrong with that or with what was written.
    ///
    /// Pre:
    ///   - It has not been called before.
    [[nodiscard]]
    auto finish() -> ustl::Option<Outcome::Failure>;

    /// How many bytes have been written.
    [[nodiscard]]
    auto size() const -> u64 {
        return m_size;
    }

  private:
    [[nodiscard]]
    auto open() -> ustl::Option<Outcome::Failure>;

    app::Path const &m_path;
    ustl::Option<app::File> m_file{};
    u64 m_size = 0;
};
} // namespace lz4

#endif // #ifndef LZ4_FILES_HPP
