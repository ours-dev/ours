/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// grep -- prints the lines of files that hold a text, and says how fast that went.
///
///   grep filesystem /vfs/tmp/text           prints each line that has "filesystem" in it
///   grep -n filesystem /a /b                with the file and the line's number before it
///   grep -rc ELF /boot                      how many lines in each file of a directory
///   grep -rq subsequent /vfs/tmp            reads all of it and prints only the last line
///
///   -r   search directories, with all that is in them
///   -c   print how many lines each file has instead of the lines
///   -n   print the number of each line
///   -i   take an ASCII letter for its other case too
///   -q   print neither lines nor counts
///   --   what follows is no option, for a text that starts with '-'
///
/// The text is taken as it is: no character in it stands for others. Options can be written
/// together and anywhere.
///
/// It exits with 0 when it found a line, 1 when it found none, and 2 when something could not be
/// read or the arguments were wrong.
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <string_view>

#include "request.hpp"
#include "search.hpp"
#include <app/text.hpp>
#include <app/tree_walk.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ustl/lazy_init.hpp>

namespace {
/// Every path there may be, and as many arguments that are none.
constexpr auto MAX_ARGUMENTS = 2 * grep::Request::MAX_PATHS;

// Each is as large as the stack.
constinit ustl::LazyInit<app::TreeWalk> WALK;
constinit std::array<u8, usize{64} << 10> BLOCK{};

auto refuse(std::string_view const why) -> int {
    auto _ = ort::debug_line({"grep: ", why});
    auto _ = ort::debug_line("usage: grep [-r] [-c] [-n] [-i] [-q] <text> <path>...");
    return 2;
}
} // namespace

auto main(int const argc, char **const argv) -> int {
    auto const given = std::span{argv, static_cast<usize>(argc)} | std::views::drop(1);
    auto arguments = std::array<std::string_view, MAX_ARGUMENTS>{};
    if (given.size() > arguments.size()) {
        return refuse("too many arguments");
    }
    std::ranges::copy(given, arguments.begin());
    auto const request = grep::Request::parse(std::span{arguments}.first(given.size()));
    if (request.is_err()) {
        return refuse(request.unwrap_err());
    }

    auto const begun = ours::clock_get_monotonic();
    auto const tally = grep::Search{*request, *WALK.init(), BLOCK}.run();
    auto const elapsed = ours::clock_get_monotonic() - begun;
    auto _ = ort::debug_line({"grep: ", app::format_transfer(tally.bytes, elapsed).view(),
                              ", lines: ", app::format_u64(tally.lines).view(),
                              ", files: ", app::format_u64(tally.files_with_lines).view(), " of ",
                              app::format_u64(tally.files).view()});
    if (tally.has_failed) {
        return 2;
    }
    if (tally.lines == 0) {
        return 1;
    }
    return 0;
}
