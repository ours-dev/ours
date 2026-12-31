/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef DD_REQUEST_HPP
#define DD_REQUEST_HPP 1

#include <ours/types.hpp>

#include <span>
#include <string_view>

#include "generator.hpp"
#include <app/path.hpp>
#include <app/text.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>
#include <ustl/variant.hpp>

namespace dd {
inline constexpr auto MAX_BLOCK_SIZE = usize{1} << 20;

/// What one run is asked to copy.
struct Request {
    /// A file, or made-up data.
    ustl::Variant<app::Path, Generator> input;

    /// The file to write, or NONE to drop what is read.
    ustl::Option<app::Path> output;

    /// How many bytes one read and one write are for, from 1 to MAX_BLOCK_SIZE.
    usize block_size;

    /// The most bytes to copy: whole blocks, or app::MAX_RATED_BYTES for a file to its end.
    u64 limit;

    /// The request the operands |args| make, the program's name not among them.
    ///
    /// Behavior: of an operand given twice, the last counts.
    ///
    /// Returns:
    ///   - What is wrong with them, as a line for the user.
    [[nodiscard]]
    static auto parse(std::span<std::string_view const> args)
        -> ustl::Result<Request, std::string_view>;
};
} // namespace dd

#endif // #ifndef DD_REQUEST_HPP
