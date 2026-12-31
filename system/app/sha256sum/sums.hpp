/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SHA256SUM_SUMS_HPP
#define SHA256SUM_SUMS_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>
#include <string_view>

#include "request.hpp"
#include <app/file.hpp>
#include <app/path.hpp>
#include <app/tree_walk.hpp>
#include <ustl/collections/static_vec.hpp>
#include <ustl/option.hpp>
#include <wire/sha256.hpp>

namespace sha256sum {
/// One run over every file a request names, which prints the sum of each:
///
///     ba7816bf...f20015ad  /path               as other systems' sha256sum does
///     sha256sum: reading /path failed: NotFound
///
/// The files are taken in batches. The calling thread reads a block of each file in the batch that
/// goes on, since fsio is for one thread, and then all threads hash those blocks. A file is a chain
/// that only one thread at a time can go along, so more threads help with more files or more
/// rounds.
///
/// It holds a path for each file of a batch, some 20 KiB in all: a program keeps it in static
/// storage.
class Sums final {
  public:
    static constexpr auto FILES_AT_ONCE = usize{16};
    static constexpr auto BLOCK_SIZE = usize{256} << 10;
    static constexpr auto MEMORY_SIZE = FILES_AT_ONCE * BLOCK_SIZE;

    struct Tally {
        /// The bytes hashed, each as many times as it was.
        u64 bytes = 0;
        /// The files whose sum was printed.
        u64 files = 0;
        /// The most threads that hashed at once.
        usize threads = 1;
        /// Whether a file or a directory was left out.
        bool has_failed = false;
    };

    /// A run for |request|, not begun, which uses |walk|, reads into |memory| and starts its
    /// threads in |vma|, this process's root region (HandleType::VmaRoot).
    ///
    /// Pre:
    ///   - The first three outlive this object, and nothing else uses |walk| and |memory| meanwhile.
    ///   - |memory| has MEMORY_SIZE bytes.
    Sums(Request const &request, app::TreeWalk &walk, std::span<u8> memory, ours::Uandle vma);

    /// Hashes the paths in the order they were given, and prints the sums in that order, whatever
    /// the number of threads.
    ///
    /// Behavior: a file is hashed |request.rounds| times over what was read of it once. When the
    /// rounds do not agree, memory or a register changed under the program: the file has no sum and
    /// counts as left out. What cannot be read is said as it is found, and left out.
    auto run() -> Tally;

  private:
    /// A file of the batch.
    struct Slot {
        app::Path path;
        /// Of what has been read.
        wire::Sha256 hash{};
        /// Open from its first block to its last, so that short files are open one at a time.
        ustl::Option<app::File> file{};
        enum class Progress : u8 { Unread, Reading, Read, LeftOut } progress = Progress::Unread;

        /// The block read last, and the hash of what came before it.
        std::string_view block{};
        wire::Sha256 hash_before{};
    };
    using Batch = ustl::collections::StaticVec<Slot, FILES_AT_ONCE>;
    using Blocks = ustl::collections::StaticVec<Slot *, FILES_AT_ONCE>;

    auto add_path(std::string_view name) -> void;
    auto add_tree(app::Path const &root) -> void;

    /// Puts the file at |path| in the batch, which is finished first when it is full.
    auto add_file(app::Path const &path) -> void;

    /// Hashes the files of the batch to their ends, prints their sums and empties it.
    auto finish_batch() -> void;

    /// Reads the next block of each file that goes on, and returns those that had one.
    [[nodiscard]]
    auto read_blocks() -> Blocks;

    /// Reads the next block of |slot| into |memory|.
    ///
    /// Returns:
    ///   - What opening or reading the file answers when it fails.
    [[nodiscard]]
    auto read_block(Slot &slot, std::span<u8> memory) const -> ours::Status;

    auto hash_blocks(Blocks const &blocks) -> void;

    /// Says that |path| cannot be read, and why.
    auto leave_out(std::string_view path, ours::Status status) -> void;

    Request const &m_request;
    app::TreeWalk &m_walk;
    std::span<u8> m_memory;
    ours::Uandle m_vma;
    Batch m_batch{};
    Tally m_tally{};
};
} // namespace sha256sum

#endif // #ifndef SHA256SUM_SUMS_HPP
