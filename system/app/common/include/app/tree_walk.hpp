/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef APP_TREE_WALK_HPP
#define APP_TREE_WALK_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>
#include <string_view>

#include <app/path.hpp>
#include <prot/io.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace app {
/// Everything below a directory, one entry a call:
///
///     walk.start(root);
///     for (;;) {
///         auto const next = walk.next();
///         if (next.is_err()) { ... continue; }
///         if (next->is_none()) { break; }
///         ... **next ...
///     }
///
/// It holds a connection and a page of names for each directory it is inside, so it is some 64 KiB,
/// as large as the stack a program starts with: a program keeps it in static storage.
class TreeWalk final {
  public:
    /// The directories it can be inside at once, the root among them.
    static constexpr auto MAX_DEPTH = usize{16};

    /// The views are valid until the next call.
    struct Entry {
        std::string_view path;
        /// The path from the root on: "a/b" for "/r/a/b" below "/r".
        std::string_view relative;
        prot::io::DirentType type;
    };

    /// What was wrong at |path|, which is valid until the next call.
    struct Failure {
        std::string_view path;
        ours::Status status;
    };

    TreeWalk();
    TreeWalk(TreeWalk const &) = delete;
    auto operator=(TreeWalk const &) -> TreeWalk & = delete;
    ~TreeWalk();

    /// Begins at the directory |root|, wherever the walk was before.
    auto start(Path const &root) -> void;

    /// The next entry, in the order the servers list them, a directory before what is in it.
    ///
    /// Behavior: a directory is opened by the call after the one that gave it, so what the caller
    /// does to it first is seen. "." and ".." are left out.
    ///
    /// Returns:
    ///   - NONE: everything has been given, or start() was never called.
    ///   - NoResource: a directory is MAX_DEPTH deep and is not entered.
    ///   - BadPath: a name is no name, or makes a path longer than fsio::MAX_PATH_LENGTH. The
    ///     failure's path is the directory it is in.
    ///   - What opening or listing a directory answers. What was listed before has been given.
    ///
    /// Post:
    ///   - After a failure the walk goes on with what follows.
    [[nodiscard]]
    auto next() -> ustl::Result<ustl::Option<Entry>, Failure>;

  private:
    /// What the next call does first.
    enum class Step : u8 {
        /// m_path is a directory just given: open it.
        Enter,

        /// m_path is an entry that is done with: go back to the directory it is in.
        GoUp,

        /// m_path is the innermost open directory: read on.
        Read,
    };

    /// A directory the walk is inside.
    struct Level {
        ours::Uandle directory = ours::Uandle::Invalid;
        /// What of |page| has not been given.
        prot::io::DirentReader entries{{}};
        /// A whole reply's worth, since a server may answer with one whatever was asked for.
        std::array<u8, prot::io::MAX_BUF> page{};
    };

    [[nodiscard]]
    auto enter() -> ours::Status;

    /// Closes the innermost directory.
    auto leave() -> void;

    [[nodiscard]]
    auto fail(ours::Status status) const -> ustl::ErrValue<Failure>;

    Path m_path;
    /// Where m_path goes on from the root's.
    usize m_relative_at = 0;
    Step m_step = Step::GoUp;
    usize m_depth = 0;
    std::array<Level, MAX_DEPTH> m_levels{};
};
} // namespace app

#endif // #ifndef APP_TREE_WALK_HPP
