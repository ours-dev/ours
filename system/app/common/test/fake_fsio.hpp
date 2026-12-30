/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_COMMON_TEST_FAKE_FSIO_HPP
#define APP_COMMON_TEST_FAKE_FSIO_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <prot/io.hpp>

/// The file calls the programs of //system/app make, answered from a table of nodes, under the names
/// fsio and the vDSO give them: a source is compiled unchanged and links against these.
///
/// As with the real calls, an open says only that it was sent: what is wrong with it is what the
/// first call on its handle answers. One that may create makes the node that is missing, whether or
/// not there is a directory for it, and one that truncates empties a file, both at once.
namespace fake {
/// The entries of a directory, a page for each call that reads them.
using Pages = std::vector<std::vector<prot::io::Dirent>>;

struct Node {
    /// What the first call on an open of this node answers.
    ours::Status opens = ours::Status::Ok;

    /// What makes it a directory. An open that asks for the other kind answers NotDir or NotFile.
    std::optional<Pages> pages = std::nullopt;

    /// What a read_dirents past the pages answers.
    ours::Status ends = ours::Status::Ok;

    /// Bytes put after the entries of the last page, which make no entry.
    std::string torn = {};

    /// A file's contents, and the most one read or write moves.
    std::string bytes = {};
    usize step = prot::io::MAX_TRANSFER_SIZE;

    /// The most a file holds.
    usize room = ~usize{0};

    /// From this position on, a read answers PeerClosed: the server is gone.
    usize breaks_at = ~usize{0};

    /// What a close answers when the open went well.
    ours::Status closes = ours::Status::Ok;
};

struct Files {
    std::map<std::string, Node, std::less<>> nodes = {};

    struct Open {
        std::string path;
        prot::io::Flags flags;
        usize position = 0;
    };

    std::map<ours::Uandle, Open> open = {};
    u32 opened = 0;
};

/// The one table, which a test empties before it fills it.
auto files() -> Files &;
} // namespace fake

#endif // #ifndef APP_COMMON_TEST_FAKE_FSIO_HPP
