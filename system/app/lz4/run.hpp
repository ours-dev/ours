/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef LZ4_RUN_HPP
#define LZ4_RUN_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <algorithm>
#include <string_view>

#include "frame.hpp"
#include "request.hpp"
#include <app/parallel.hpp>
#include <ustl/option.hpp>

namespace lz4 {
/// How a run went.
struct Outcome {
    struct Failure {
        enum class Doing : u8 {
            Reading,
            Writing,
            GettingMemory,
        };

        Doing doing;
        /// Words for the user.
        std::string_view why;
    };

    /// The bytes of the uncompressed file that were read, or written.
    u64 content = 0;

    /// The bytes of the compressed file that were written, or read.
    u64 compressed = 0;

    /// The most threads that worked at once.
    usize threads = 1;

    /// What ended the run early.
    ustl::Option<Failure> failure = ustl::NONE;
};

/// A run works on a batch of blocks at a time. The calling thread reads them all, since fsio is for
/// one thread; all threads work on them; and the calling thread writes them in their order.
///
/// So the output is the same whatever the number of threads, and is opened, which empties it, only
/// once the first batch is there to be written: an input that is wrong from its start costs the
/// output nothing. After a later failure the output has the batches before.
inline constexpr auto MAX_BATCH = usize{64};

/// How many blocks of |block_size| are in a batch for |threads| threads: 4 MiB of them, but at
/// least one for each thread.
///
/// Pre:
///   - |threads| is at most app::MAX_WORKERS.
constexpr auto batch_of(BlockSize const block_size, usize const threads) -> usize {
    static_assert(app::MAX_WORKERS <= MAX_BATCH);
    return std::max((usize{4} << 20) / block_size.bytes(), threads);
}

/// Compresses |request.input| into |request.output|, a frame, as |packing| says, with |vma| being
/// this process's root region (HandleType::VmaRoot).
[[nodiscard]]
auto compress(Request const &request, Request::Packing const &packing, ours::Uandle vma) -> Outcome;

/// Decompresses the frame |request.input| is into |request.output|, with |vma| being this process's
/// root region (HandleType::VmaRoot).
///
/// Behavior: what the frame has of checksums and of its content's size is compared, so a run
/// without a failure wrote what was compressed. A file that goes on after its frame is a failure
/// too, since what is there would be left out.
[[nodiscard]]
auto decompress(Request const &request, ours::Uandle vma) -> Outcome;
} // namespace lz4

#endif // #ifndef LZ4_RUN_HPP
