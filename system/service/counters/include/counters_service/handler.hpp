/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef COUNTERS_SERVICE_HANDLER_HPP
#define COUNTERS_SERVICE_HANDLER_HPP 1

#include <ours/types.hpp>

#include <array>
#include <string_view>

#include <counters/counter_set.hpp>
#include <counters/group.hpp>
#include <ioservice/server.hpp>
#include <prot/io.hpp>

namespace counters_service {
/// The content of the directory `counters`: the kernel's counters as a tree of files, read only.
///
///   counters/                       the groups, in name order, then .group
///     schedule/                     a group: the counters whose names begin "schedule."
///       steals                      a counter: its current value in decimal and a newline
///       steal_ns
///       .group                      every counter below the directory, a line each
///     dispatcher/vmo/create
///
/// The dotted name of the kernel's counter is the path with its slashes read as dots, and the
/// tree of names (counters::Index) is where the two are told apart, so a program that maps the
/// counters itself and this directory agree on every name. A group is a directory, so a component
/// can be given one group alone by offering the subdirectory. `.group` holds a line
/// "<name> <value>" for each counter at or below its directory, named from that directory ("vmo.create"
/// in dispatcher/); no counter's name begins with a dot, so it can be no counter's.
///
/// Nothing is kept per object: a cookie is the node, and a file is rendered when it is read, so a
/// Read says what the counters are when it is asked and the values move between two Reads. A group
/// is rendered whole at each Read, so a group longer than one Read carries (none is) would be read
/// in passes that can disagree; one Read of it never does, and no two counters are read at one
/// instant.
///
/// Everything is answered at once, and the handler is called by one thread, the Loop's, so its
/// scratch buffers serve one call at a time.
class Handler final: public ioservice::NodeHandler {
  public:
    /// The name of the file that reads a whole group.
    static constexpr auto GROUP_FILE = counters::GROUP_FILE;

    /// Special root files that expose the underlying read-only kernel VMOs through
    /// get_backing_memory(), so higher-level metrics services can map them zero-copy.
    static constexpr auto NAMES_FILE = std::string_view{".names"};
    static constexpr auto COUNTS_FILE = std::string_view{".counts"};

    /// Callback that duplicates a backing VMO handle with read-only rights.
    using DuplicateVmoFn = auto (*)(ours::Uandle) -> ustl::Result<ours::Uandle, ours::Status>;

    /// |counters| must outlive the handler.
    explicit Handler(counters::CounterSet const &counters,
                     ours::Uandle const names_vmo = ours::Uandle::Invalid,
                     ours::Uandle const counts_vmo = ours::Uandle::Invalid,
                     DuplicateVmoFn const duplicate_vmo = nullptr)
        : m_counters(counters)
        , m_names_vmo(names_vmo)
        , m_counts_vmo(counts_vmo)
        , m_duplicate_vmo(duplicate_vmo) {}

    /// Walks |path| in the tree from the root, or from the directory |directory| names. A path
    /// that reaches a group is a directory; one that reaches a counter, a .group, .names, or
    /// .counts is a file. NotFound for a name the tree lacks, NotDir for a path that goes on below
    /// a file, and AccessDenied for a request for any right but reading.
    [[nodiscard]]
    auto open(u64 value, ustl::Option<u64> directory, std::string_view path, prot::io::Flags flags,
              ioservice::Ticket ticket) -> ioservice::Answer<ioservice::OpenResult> override;

    /// The text of the file |cookie| names from |offset|. NotFile for a directory or VMO-only
    /// file. Reads at offset == 0 take a fresh snapshot in |m_text|; subsequent reads at
    /// offset > 0 for the same cookie reuse that snapshot so chunked reads stay consistent.
    [[nodiscard]]
    auto read(u64 value, u64 cookie, u64 offset, u64 count, ioservice::Ticket ticket)
        -> ioservice::Answer<ioservice::ReadResult> override;

    /// The children of the directory |cookie| names, then its .group (and .names/.counts at the
    /// root). |cursor| is how many entries have been listed. NotDir for a file; BufferTooSmall for
    /// a first entry that does not fit.
    [[nodiscard]]
    auto read_dirents(u64 value, u64 cookie, u64 cursor, u64 max_bytes, ioservice::Ticket ticket)
        -> ioservice::Answer<ioservice::EntriesResult> override;

    /// Returns a read-only handle to the kernel names or counts VMO for .names/.counts;
    /// NotSupported for synthesized text files.
    [[nodiscard]]
    auto get_backing_memory(u64 value, u64 cookie, prot::io::VmoFlags flags,
                            ioservice::Ticket ticket)
        -> ioservice::Answer<ioservice::VmoResult> override;

    [[nodiscard]]
    auto clone(u64 value, u64 cookie) -> ustl::Result<u64, ours::Status> override;

    auto release(u64 value, u64 cookie) -> void override;

  private:
    /// What the longest listing of a directory takes: a counter's name is at most MAX_NAME_BYTES, and no
    /// directory has more children than there are counters, besides .group and optional root files.
    static constexpr auto LISTING_MAX =
        (counters::MAX_COUNTERS + 3) * (prot::io::DIRENT_HEADER_SIZE + counters::MAX_NAME_BYTES);

    [[nodiscard]]
    auto open_now(ustl::Option<u64> directory, std::string_view path, prot::io::Flags flags) const
        -> ioservice::OpenResult;

    counters::CounterSet const &m_counters;
    ours::Uandle m_names_vmo;
    ours::Uandle m_counts_vmo;
    DuplicateVmoFn m_duplicate_vmo;

    /// The text of the file being read, and the entries of the directory being listed: the span a
    /// call answers with lies in one of them until the Server has copied it.
    std::array<char, counters::GROUP_TEXT_MAX> m_text{};
    usize m_snapshot_len = 0;
    u64 m_snapshot_cookie = 0;
    bool m_has_snapshot = false;
    std::array<u8, LISTING_MAX> m_listing{};
};
} // namespace counters_service

#endif // #ifndef COUNTERS_SERVICE_HANDLER_HPP
