/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef SHELL_JOBS_HPP
#define SHELL_JOBS_HPP 1

#include <ours/status.hpp>
#include <ours/types.hpp>

#include <array>
#include <span>
#include <string_view>

#include <app/text.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace shell {
/// The most characters of one command line.
inline constexpr auto MAX_LINE_SIZE = usize{127};

/// What one line asks for.
struct Command {
    /// The program or the built-in, then its arguments. Empty for a blank line.
    std::span<std::string_view const> args;
    bool in_background = false;

    /// The command that |words|, the words of one line, say.
    ///
    /// Behavior: a line that ends in `&`, as a word or as the end of the last one, is one for the
    /// background, and the `&` is cut off |words|.
    ///
    /// Returns:
    ///   - NONE: an `&` ends any other word, or has no command before it.
    [[nodiscard]]
    static auto parse(std::span<std::string_view> words) -> ustl::Option<Command>;
};

/// What |process|, which has ended, ended with: what it returned, or a TASK_RETCODE_* value.
///
/// Returns:
///   - What object_get_info answers when it fails.
[[nodiscard]]
auto exit_code_of(ours::Uandle process) -> ustl::Result<i64, ours::Status>;

/// The programs running in the background, each under the lowest number from 1 that was free. They
/// are the shell's jobs, not the kernel's: the table holds a process handle for each and lets go of
/// it once it has said how the program ended. What it says goes to the debug console, a line a job.
class JobTable final {
  public:
    static constexpr auto MAX_JOBS = usize{16};

    /// How a job ended.
    struct Ended {
        usize number;
        app::Text<MAX_LINE_SIZE> command;
        ustl::Result<i64, ours::Status> exit_code;
    };

    JobTable() = default;
    JobTable(JobTable const &) = delete;
    auto operator=(JobTable const &) -> JobTable & = delete;

    /// The programs still running run on.
    ~JobTable();

    /// Whether add() has a place.
    ///
    /// Behavior: a full table first reports the jobs that ended, which frees theirs.
    [[nodiscard]]
    auto make_room() -> bool;

    /// Follows |process|, which the command |args| started, and returns the job's number.
    ///
    /// Behavior: |process| is the table's from here on, and closed after a failure.
    ///
    /// Returns:
    ///   - What the kernel answers when it cannot watch |process|. The program runs on, and its end
    ///     will not be said.
    ///
    /// Pre:
    ///   - make_room() was true, and nothing has been added since.
    ///   - |args| are from one line, so they fit MAX_LINE_SIZE with a space between them.
    [[nodiscard]]
    auto add(ours::Uandle process, std::span<std::string_view const> args)
        -> ustl::Result<usize, ours::Status>;

    /// Takes the job that ended first off the table, waiting for one until |deadline|, 0 or
    /// INSTANT_INFINITE.
    ///
    /// Returns:
    ///   - NotFound: no job is on the table, so none will end.
    ///   - TimeOut: |deadline| is 0 and all of them run.
    ///   - What port_wait answers when it fails otherwise.
    [[nodiscard]]
    auto next_ended(ours::Instant deadline) -> ustl::Result<Ended, ours::Status>;

    /// Says of each job that ended how it did, as "[1] done dd in=zero (exit=0)".
    auto report_ended() -> void;

    /// Lists the jobs on the table, as "[1] running dd in=zero".
    auto show_running() const -> void;

    /// Waits until the job |number| has ended and is reported, or says there is no such job.
    ///
    /// Behavior: a job that ends meanwhile is reported too.
    auto wait_for(usize number) -> void;

    /// Waits until every job has ended and is reported.
    auto wait_for_all() -> void;

  private:
    struct Job {
        ours::Uandle process;
        app::Text<MAX_LINE_SIZE> command;
    };

    [[nodiscard]]
    auto has(usize number) const -> bool;

    /// Whether a job ended by |deadline|, and was reported. Says why when it cannot tell.
    auto report_next(ours::Instant deadline) -> bool;

    /// Where every job's wait for its end delivers, under the job's number. Made with the first job.
    ours::Uandle m_port = ours::Uandle::Invalid;

    /// The job |number| is at |number| - 1. A place is emptied by the packet of its own wait, so the
    /// port never holds one of a job that is gone.
    std::array<ustl::Option<Job>, MAX_JOBS> m_jobs{};
};
} // namespace shell

#endif // #ifndef SHELL_JOBS_HPP
