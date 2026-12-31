/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef DD_COPY_HPP
#define DD_COPY_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>

#include "request.hpp"
#include <ustl/option.hpp>

namespace dd {
/// How a copy went.
struct Outcome {
    enum class Side : u8 {
        Input,
        Output,
    };

    struct Failure {
        Side side;
        ours::Status status;
    };

    /// The bytes of the blocks that were read and written whole.
    u64 copied = 0;

    /// What ended the copy early.
    ustl::Option<Failure> failure = ustl::NONE;
};

/// Copies what |request| asks for, a block at a time through |block|.
///
/// Behavior: the output is opened, which empties it, once the first block has been read, so an
/// input that cannot be read costs the output nothing.
///
/// Pre:
///   - |block| is request.block_size bytes.
///
/// Post:
///   - After a failure, the output may also hold a part of the block that failed.
[[nodiscard]]
auto copy(Request const &request, std::span<u8> block) -> Outcome;
} // namespace dd

#endif // #ifndef DD_COPY_HPP
