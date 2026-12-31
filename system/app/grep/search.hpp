/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef GREP_SEARCH_HPP
#define GREP_SEARCH_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>
#include <string_view>

#include "request.hpp"
#include "scanner.hpp"
#include <app/path.hpp>
#include <app/tree_walk.hpp>

namespace grep {
/// One run over every file a request names, which prints what it finds:
///
///     text                                     a line, in the one file there is
///     /path:text                               a line, when there may be more files
///     /path:12:text                            the same with its number
///     /path:3                                  how many lines, in place of them
///     grep: /path: binary lines, not shown: 2  lines with bytes a terminal takes for commands
///     grep: reading /path failed: NotFound     what is left out of the search
class Search final {
  public:
    struct Tally {
        u64 bytes = 0;
        /// The lines found.
        u64 lines = 0;
        /// The files read to their end, and those of them that had such a line.
        u64 files = 0;
        u64 files_with_lines = 0;
        /// Whether something was left out.
        bool has_failed = false;
    };

    /// A search for what |request| says, not begun, which uses |walk| and reads through |block|.
    ///
    /// Pre:
    ///   - The three outlive the search, and nothing else uses |walk| and |block| meanwhile.
    ///   - |block| has room for a whole reply, prot::io::MAX_BUF bytes.
    Search(Request const &request, app::TreeWalk &walk, std::span<u8> block);

    /// Searches the paths in the order they were given, and each file to its end, also when the
    /// request shows nothing.
    ///
    /// Behavior: what cannot be read is said and left out. A file that breaks off has its lines
    /// before that printed, but no count.
    auto run() -> Tally;

  private:
    auto search_path(std::string_view name) -> void;
    auto search_tree(app::Path const &root) -> void;
    auto search_file(std::string_view path) -> void;

    /// Prints |line| of the file at |path|.
    auto print(std::string_view path, Scanner::Line const &line) const -> void;

    /// Says that |path| cannot be read, and why.
    auto leave_out(std::string_view path, ours::Status status) -> void;

    /// What a line about the file at |path| starts with: the path and a ':', or neither.
    struct Prefix {
        std::string_view path;
        std::string_view colon;
    };
    [[nodiscard]]
    auto prefix_of(std::string_view path) const -> Prefix;

    Request const &m_request;
    app::TreeWalk &m_walk;
    std::span<u8> m_block;
    Tally m_tally{};
};
} // namespace grep

#endif // #ifndef GREP_SEARCH_HPP
