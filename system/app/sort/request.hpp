/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SORT_REQUEST_HPP
#define SORT_REQUEST_HPP 1

#include <ours/types.hpp>

#include <span>
#include <string_view>

#include "order.hpp"
#include <app/path.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace sort {
/// What one run is asked to sort.
struct Request {
    app::Path input;

    /// Where the lines go, which may be |input|, or NONE for the console.
    ustl::Option<app::Path> output;

    Order::Rules rules;

    /// The most threads to work on, from 1 to app::MAX_WORKERS.
    usize threads;

    /// The request the arguments |args| make, the program's name not among them.
    ///
    /// Returns:
    ///   - What is wrong with them, as a line for the user.
    [[nodiscard]]
    static auto parse(std::span<std::string_view const> args)
        -> ustl::Result<Request, std::string_view>;
};
} // namespace sort

#endif // #ifndef SORT_REQUEST_HPP
