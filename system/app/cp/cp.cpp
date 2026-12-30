/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// cp -- copies a file, or a directory with all that is in it, and says how fast that went.
///
///   cp /boot/bin/dd /vfs/tmp/other      copies a file to that name
///   cp /boot/bin/dd /vfs/tmp            copies it to /vfs/tmp/dd
///   cp -r /boot /vfs/tmp                copies a directory to /vfs/tmp/boot
///
/// A file that is there is replaced, and a directory that is there is added to. What cannot be read
/// is named and left out; the first thing that cannot be written ends the copy.
///
/// It exits with 0 when all of it was copied, 1 when something was not, and 2 when the arguments
/// were wrong.
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <string_view>

#include "copy.hpp"
#include "request.hpp"
#include <app/text.hpp>
#include <app/tree_walk.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ustl/lazy_init.hpp>

namespace {
/// More than there are arguments, for an option given twice.
constexpr auto MAX_ARGUMENTS = usize{16};

// Each is as large as the stack.
constinit ustl::LazyInit<app::TreeWalk> WALK;
constinit std::array<u8, usize{64} << 10> BLOCK{};

auto refuse(std::string_view const why) -> int {
    auto _ = ort::debug_line({"cp: ", why});
    auto _ = ort::debug_line("usage: cp [-r] <source> <target>");
    return 2;
}

auto report(cp::Copy::Failure const &failure) -> void {
    auto const doing = failure.side == cp::Copy::Failure::Side::Source
                           ? std::string_view{"reading "}
                           : std::string_view{"writing "};
    auto _ = ort::debug_line(
        {"cp: ", doing, failure.path, " failed: ", ours::to_string(failure.status)});
}

auto report(cp::Copy::Tally const &tally, ours::Instant const elapsed) -> void {
    auto _ = ort::debug_line({"cp: ", app::format_u64(tally.bytes).view(), " bytes in ",
                              app::format_u64(static_cast<u64>(elapsed) / 1'000'000).view(),
                              " ms, ", app::format_rate(tally.bytes, elapsed).view(),
                              ", files: ", app::format_u64(tally.files).view(),
                              ", directories: ", app::format_u64(tally.directories).view()});
}
} // namespace

auto main(int const argc, char **const argv) -> int {
    auto const given = std::span{argv, static_cast<usize>(argc)} | std::views::drop(1);
    auto arguments = std::array<std::string_view, MAX_ARGUMENTS>{};
    if (given.size() > arguments.size()) {
        return refuse("too many arguments");
    }
    std::ranges::copy(given, arguments.begin());
    auto const request = cp::Request::parse(std::span{arguments}.first(given.size()));
    if (request.is_err()) {
        return refuse(request.unwrap_err());
    }

    auto const begun = ours::clock_get_monotonic();
    auto const plan = cp::Plan::make(*request, BLOCK);
    if (plan.is_err()) {
        auto _ = ort::debug_line({"cp: ", plan.unwrap_err()});
        return 1;
    }
    auto copy = cp::Copy{*plan, *WALK.init(), BLOCK};
    auto exit_code = 0;
    for (auto failure = copy.run(); failure.is_some(); failure = copy.run()) {
        report(*failure);
        exit_code = 1;
    }
    report(copy.tally(), ours::clock_get_monotonic() - begun);
    return exit_code;
}
