/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef CP_REQUEST_HPP
#define CP_REQUEST_HPP 1

#include <span>
#include <string_view>

#include <app/path.hpp>
#include <ustl/result.hpp>

namespace cp {
/// What one run is asked to copy.
struct Request {
    app::Path source;

    /// The copy's name, or the directory it goes into.
    app::Path target;

    /// Whether a directory may be copied, with all that is in it.
    bool recursive;

    /// The request the arguments |args| make, the program's name not among them.
    ///
    /// Returns:
    ///   - What is wrong with them, as a line for the user.
    [[nodiscard]]
    static auto parse(std::span<std::string_view const> args)
        -> ustl::Result<Request, std::string_view>;
};
} // namespace cp

#endif // #ifndef CP_REQUEST_HPP
