/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_PATH_HPP
#define APP_PATH_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>
#include <string_view>

#include <fsio/path.hpp>
#include <ustl/result.hpp>

namespace app {
/// An absolute path, held in place: "/", or names each after a '/', none of them empty, "." or
/// "..". Two paths are therefore the same place when they are the same text, and one is inside
/// another when it goes on from it. That is by the text alone: a directory mounted at two places
/// has two paths.
///
/// It takes 1 KiB, a sixty-fourth of the stack a program starts with.
class Path final {
  public:
    /// The path |text| names, cleaned as fsio::open() cleans it.
    ///
    /// Returns:
    ///   - NotFound: |text| does not start with '/'. A program is started without a working
    ///     directory, so fsio::open() answers the same.
    ///   - BadPath: |text| is longer than fsio::MAX_PATH_LENGTH.
    [[nodiscard]]
    static auto parse(std::string_view text) -> ustl::Result<Path, ours::Status>;

    [[nodiscard]]
    auto view() const [[clang::lifetimebound]] -> std::string_view {
        return {m_chars.data(), m_size};
    }

    /// The last name, empty for "/".
    [[nodiscard]]
    auto name() const [[clang::lifetimebound]] -> std::string_view;

    /// Whether this is |directory| or somewhere inside it.
    [[nodiscard]]
    auto is_at_or_below(Path const &directory) const -> bool;

    /// Goes down to |relative|, one name or several joined by '/'.
    ///
    /// Returns:
    ///   - BadPath: a name in |relative| is empty, "." or "..", or the whole is longer than
    ///     fsio::MAX_PATH_LENGTH. The path is as it was.
    [[nodiscard]]
    auto push(std::string_view relative) -> ours::Status;

    /// Goes up to the directory the last name is in; "/" stays.
    auto pop() -> void;

  private:
    Path() = default;

    std::array<char, fsio::MAX_PATH_LENGTH> m_chars{};
    usize m_size = 0;
};
} // namespace app

#endif // #ifndef APP_PATH_HPP
