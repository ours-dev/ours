/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef LZ4_REQUEST_HPP
#define LZ4_REQUEST_HPP 1

#include <ours/types.hpp>

#include <span>
#include <string_view>

#include "codec.hpp"
#include "frame.hpp"
#include <app/path.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace lz4 {
/// What one run is asked to compress or decompress.
struct Request {
    struct Packing {
        Level level;
        BlockSize block_size;
    };

    /// Two files, not the same.
    app::Path input;
    app::Path output;

    /// How to compress, or NONE to decompress: a frame says itself how it was made.
    ustl::Option<Packing> packing;

    /// The most threads to work on, from 1 to app::MAX_WORKERS.
    usize threads;

    /// The request the arguments |args| make, the program's name not among them.
    ///
    /// Behavior: of an option given twice, the last counts.
    ///
    /// Returns:
    ///   - What is wrong with them, as a line for the user.
    [[nodiscard]]
    static auto parse(std::span<std::string_view const> args)
        -> ustl::Result<Request, std::string_view>;
};
} // namespace lz4

#endif // #ifndef LZ4_REQUEST_HPP
