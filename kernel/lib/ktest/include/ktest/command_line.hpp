/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The `ktest` command line, checked: which selection it names, whether its
// words fit that selection's shape, and the plan a live run walks. Pure
// decisions with no side effect -- no logging, no run, no registry -- so the
// host tests drive every rule and every refusal line the booted command can
// print. What needs the kernel (entering the run, the linked registries,
// printing) stays with the command in runner.cpp.
#ifndef KTEST_COMMAND_LINE_HPP
#define KTEST_COMMAND_LINE_HPP 1

#include <ktest/format.hpp>
#include <ktest/run_plan.hpp>

#include <span>
#include <string_view>

#include <gktl/options.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace ktest {

/// What a checked line asks the command to do.
enum class Selection {
    /// Print the registry: `sel=list` or `sel=?`.
    List,
    /// Run the death tests, one boot each: `sel=death [filter=<glob>]`.
    Death,
    /// Run the live tests: `sel=all`, a bare `ktest`, or `sel=<filter>`.
    Live,
};

struct Request {
    Selection selection{Selection::Live};
    /// The glob a Death or Live run selects with; empty selects every test.
    /// It points into the console line.
    std::string_view filter;
    /// How a Live run walks the registry, and the words its tests read.
    RunPlan plan{};
};

/// Checks `ktest` lines. One object lives in static storage: the declared
/// options, the parse and the answer are a few kilobytes, and the whole test
/// run nests below the command's frame on one kernel stack, so none of it
/// belongs on that frame. The command keeps one line in flight at a time,
/// so one answer slot is enough.
class CommandLine final {
  public:
    CommandLine();

    // add() hands out handles into this object's own option table.
    CommandLine(CommandLine const &) = delete;
    auto operator=(CommandLine const &) -> CommandLine & = delete;
    CommandLine(CommandLine &&) = delete;
    auto operator=(CommandLine &&) -> CommandLine & = delete;
    ~CommandLine() = default;

    /// Checks |words|, the line after the command name. Answers the request
    /// they make, or none when they break a rule, in which case refusal()
    /// holds the console line. Either answer stays valid until the next call.
    [[nodiscard]]
    auto plan(std::span<std::string_view const> words) -> ustl::Option<Request const &>;

    /// Why the last plan() refused its line: the text after `ktest: ERROR `.
    [[nodiscard]]
    auto refusal() const -> std::string_view {
        return m_refusal;
    }

  private:
    /// Records a refusal and answers none, so a rule reads
    /// `return refuse("...")`.
    template <typename... Args>
    auto refuse(std::format_string<Args...> format, Args &&...args)
        -> ustl::Option<Request const &> {
        auto buffer = internal::make_buffer(m_refusal_text, sizeof(m_refusal_text));
        internal::append_format(buffer, format, std::forward<Args>(args)...);
        m_refusal = internal::finish(buffer);
        return ustl::NONE;
    }

    auto refuse_rejection(gktl::Rejection const &rejection) -> ustl::Option<Request const &>;

    gktl::Options m_options{"ktest"};
    ustl::Result<gktl::Parsed, gktl::Rejection> m_parsed{ustl::ok(gktl::Parsed{})};
    Request m_request{};
    char m_refusal_text[internal::MESSAGE_ROOM]{};
    std::string_view m_refusal;
};

} // namespace ktest

#endif // #ifndef KTEST_COMMAND_LINE_HPP
