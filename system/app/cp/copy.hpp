/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef CP_COPY_HPP
#define CP_COPY_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <span>
#include <string_view>

#include "request.hpp"
#include <app/path.hpp>
#include <app/tree_walk.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace cp {
/// What a request comes to with the files as they are.
struct Plan {
    app::Path source;

    /// The copy's own name.
    app::Path target;

    /// Whether |source| is a directory.
    bool is_tree;

    /// Looks at what |request| names, through |page|.
    ///
    /// Behavior: a target that is a directory takes the copy in, under the source's name. Only
    /// what can be listed counts as a directory, so whatever is wrong with a path is left for the
    /// copy to find.
    ///
    /// Returns:
    ///   - Why there is nothing to be copied, as a line for the user.
    ///
    /// Pre:
    ///   - |page| has room for a whole reply, prot::io::MAX_BUF bytes.
    [[nodiscard]]
    static auto make(Request const &request, std::span<u8> page)
        -> ustl::Result<Plan, std::string_view>;
};

/// A copy under way, from one thing that goes wrong to the next:
///
///     auto copy = Copy{plan, walk, block};
///     for (auto failure = copy.run(); failure.is_some(); failure = copy.run()) { ... }
///
/// What cannot be read is left out and the rest is copied. A target that fails ends the copy, since
/// what comes after it would most likely fail in the same way. What was copied stays.
class Copy final {
  public:
    struct Failure {
        enum class Side : u8 {
            Source,
            Target,
        };

        Side side;
        /// Valid until the next run().
        std::string_view path;
        ours::Status status;
    };

    /// What has been copied whole, and the bytes, which count what was written of other files too.
    struct Tally {
        u64 files = 0;
        u64 directories = 0;
        u64 bytes = 0;
    };

    /// A copy of what |plan| says, not begun, which uses |walk| and, for the bytes on their way,
    /// |block|.
    ///
    /// Pre:
    ///   - |walk| and |block| outlive the copy, and nothing else uses them meanwhile.
    ///   - |block| is not empty.
    Copy(Plan const &plan, app::TreeWalk &walk, std::span<u8> block);

    /// Copies until something fails or all of it is done.
    ///
    /// Behavior: a file is opened for writing, which empties it, once the first block of its source
    /// has been read. A directory that is there already keeps what else it has.
    ///
    /// Returns:
    ///   - NONE: the copy has ended.
    ///   - NotFile, on the target's side: a directory is where the file would go.
    ///   - NotDir, on the target's side: a file is where the directory would go.
    ///   - BadPath, on the target's side: a path there is longer than fsio::MAX_PATH_LENGTH. The
    ///     failure's path is the plan's target.
    ///   - Whatever else the servers answer to the calls on that path, or TreeWalk::next() finds.
    ///
    /// Post:
    ///   - A file that failed after its first block is there with what came before.
    [[nodiscard]]
    auto run() -> ustl::Option<Failure>;

    [[nodiscard]]
    auto tally() const -> Tally const & {
        return m_tally;
    }

  private:
    enum class Step : u8 {
        Begin,
        Walk,
        Done,
    };

    /// Copies what is at m_plan.source, and of a directory only itself.
    [[nodiscard]]
    auto copy_root() -> ustl::Option<Failure>;

    /// Copies what the walk gives next.
    [[nodiscard]]
    auto copy_next() -> ustl::Option<Failure>;

    /// Copies the file |source| to m_target.
    [[nodiscard]]
    auto copy_file(std::string_view source) -> ustl::Option<Failure>;

    /// Makes the directory m_target unless it is there.
    [[nodiscard]]
    auto make_directory() -> ustl::Option<Failure>;

    /// A failure to write m_target, which ends the copy.
    [[nodiscard]]
    auto target_failed(ours::Status status) -> ustl::Option<Failure>;

    Plan m_plan;
    /// Where what is being copied goes.
    app::Path m_target;
    app::TreeWalk &m_walk;
    std::span<u8> m_block;
    Tally m_tally{};
    Step m_step = Step::Begin;
};
} // namespace cp

#endif // #ifndef CP_COPY_HPP
