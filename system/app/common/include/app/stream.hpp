/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_STREAM_HPP
#define APP_STREAM_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>
#include <string_view>

#include <app/file.hpp>
#include <app/path.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace app {
/// What ended a run early, in words for the user: "<doing> <what> failed: <why>".
struct Failure {
    std::string_view doing;
    std::string_view what;
    std::string_view why;

    /// Reading |path| failed, for the reason |why|.
    [[nodiscard]]
    static auto reading(Path const &path [[clang::lifetimebound]], std::string_view const why)
        -> Failure {
        return {.doing = "reading", .what = path.view(), .why = why};
    }

    /// Writing |path| failed, for the reason |why|.
    [[nodiscard]]
    static auto writing(Path const &path [[clang::lifetimebound]], std::string_view const why)
        -> Failure {
        return {.doing = "writing", .what = path.view(), .why = why};
    }

    /// The kernel had no memory to work in and answered |status|.
    [[nodiscard]]
    static auto getting_memory(ours::Status const status) -> Failure {
        return {.doing = "getting", .what = "memory", .why = ours::to_string(status)};
    }
};

/// The file a program reads, from its start on.
class Input final {
  public:
    /// The file at |path|, which outlives this object and is opened by the first read().
    explicit Input(Path const &path) : m_path(path) {}

    /// Reads the next bytes into |memory|, and returns them: fewer than |memory| has only at the
    /// file's end.
    ///
    /// Returns:
    ///   - What opening or reading the file answers when it fails.
    [[nodiscard]]
    auto read(std::span<u8> memory) -> ustl::Result<std::span<u8 const>, Failure>;

    /// How many bytes have been read.
    [[nodiscard]]
    auto size() const -> u64 {
        return m_size;
    }

  private:
    Path const &m_path;
    ustl::Option<File> m_file{};
    u64 m_size = 0;
};

/// The file a program writes, from its start on.
class Output final {
  public:
    /// The file at |path|, which outlives this object and is as it was until the first write() or
    /// finish() makes or empties it.
    explicit Output(Path const &path) : m_path(path) {}

    /// Writes all of |bytes| after what has been written, and returns what went wrong.
    [[nodiscard]]
    auto write(std::span<u8 const> bytes) -> ustl::Option<Failure>;

    /// Closes the file, and returns what went wrong with that or with what was written.
    ///
    /// Pre:
    ///   - It has not been called before.
    [[nodiscard]]
    auto finish() -> ustl::Option<Failure>;

    /// How many bytes have been written.
    [[nodiscard]]
    auto size() const -> u64 {
        return m_size;
    }

  private:
    [[nodiscard]]
    auto open() -> ustl::Option<Failure>;

    [[nodiscard]]
    auto failed(ours::Status status) const -> ustl::Option<Failure>;

    Path const &m_path;
    ustl::Option<File> m_file{};
    u64 m_size = 0;
};
} // namespace app

#endif // #ifndef APP_STREAM_HPP
