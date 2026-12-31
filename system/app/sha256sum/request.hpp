/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SHA256SUM_REQUEST_HPP
#define SHA256SUM_REQUEST_HPP 1

#include <ours/types.hpp>

#include <span>
#include <string_view>

#include <ustl/collections/static_vec.hpp>
#include <ustl/result.hpp>

namespace sha256sum {
/// What one run is asked to hash, and how.
struct Request {
    /// More than a line typed at the shell can hold.
    static constexpr auto MAX_PATHS = usize{16};

    /// Nothing stops a program that has been started, so there is an end to what can be asked.
    static constexpr auto MAX_ROUNDS = usize{10'000};

    /// As they were given: files, or directories to hash all of.
    ustl::collections::StaticVec<std::string_view, MAX_PATHS> paths{};

    /// Whether a directory may be hashed.
    bool recursive = false;

    /// The most threads to hash on, from 1 to app::MAX_WORKERS.
    usize threads = 1;

    /// How many times each file is hashed, from 1 to MAX_ROUNDS.
    usize rounds = 1;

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
} // namespace sha256sum

#endif // #ifndef SHA256SUM_REQUEST_HPP
