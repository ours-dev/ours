/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef GREP_REQUEST_HPP
#define GREP_REQUEST_HPP 1

#include <ours/types.hpp>

#include <span>
#include <string_view>

#include "pattern.hpp"
#include <ustl/collections/static_vec.hpp>
#include <ustl/result.hpp>

namespace grep {
/// What one run is asked to look for, and where.
struct Request {
    /// More than a line typed at the shell can hold.
    static constexpr auto MAX_PATHS = usize{16};

    enum class Show : u8 {
        /// The lines found.
        Lines,

        /// How many there are in each file.
        Counts,

        Nothing,
    };

    Pattern pattern;

    /// As they were given: files, or directories to search all of.
    ustl::collections::StaticVec<std::string_view, MAX_PATHS> paths;

    /// Whether a directory may be searched.
    bool recursive;

    /// Whether a line is shown with its number.
    bool numbered;

    Show show;

    /// The request the arguments |args| make, the program's name not among them.
    ///
    /// Behavior: the paths it names are views into |args|.
    ///
    /// Returns:
    ///   - What is wrong with them, as a line for the user.
    [[nodiscard]]
    static auto parse(std::span<std::string_view const> args)
        -> ustl::Result<Request, std::string_view>;
};
} // namespace grep

#endif // #ifndef GREP_REQUEST_HPP
