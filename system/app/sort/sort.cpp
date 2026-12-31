/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// sort -- puts the lines of a file in order, and says how fast that went.
///
///   sort /vfs/tmp/names                         prints the lines
///   sort -j 4 /vfs/tmp/text /vfs/tmp/sorted     writes them, sorted on four threads
///   sort -nru /vfs/tmp/sizes /vfs/tmp/sizes     by number, the largest first, each once, in place
///
///   -r   the other way round
///   -u   of lines that are the same, the first alone
///   -n   by the number a line starts with, such as 12, -3 or 0.25; without one it counts as 0
///   -j   work on that many threads, 1 to 16; 1 without it
///
/// Without -n, lines go by their bytes, as other systems' sort has them in the C locale. The result
/// does not depend on -j. The file is sorted in memory, so it has at most 256 MiB, and is work for
/// one thread until it has some thousand lines. The output is made or emptied once the lines are in
/// order.
///
/// It exits with 0 when all went well, 1 when something could not be read or written or there was
/// not the memory, and 2 when the arguments were wrong.
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <string_view>

#include "order.hpp"
#include "request.hpp"
#include "run.hpp"
#include <app/text.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ort/startup.hpp>

namespace {
/// More than there are arguments, for those given twice.
constexpr auto MAX_ARGUMENTS = usize{16};

constexpr auto MAX_SIZE = usize{256} << 20;
static_assert(MAX_SIZE <= sort::Order::MAX_TEXT);

auto refuse(std::string_view const why) -> int {
    auto _ = ort::debug_line({"sort: ", why});
    auto _ = ort::debug_line("usage: sort [-r] [-u] [-n] [-j <threads>] <input> [<output>]");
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
    auto const request = sort::Request::parse(std::span{arguments}.first(given.size()));
    if (request.is_err()) {
        return refuse(request.unwrap_err());
    }

    auto const vma = ort::take_startup_handle(ours::HandleType::VmaRoot, 0);
    auto const begun = ours::clock_get_monotonic();
    auto const outcome = sort::run(*request, MAX_SIZE, vma);
    auto const elapsed = ours::clock_get_monotonic() - begun;
    if (outcome.failure.is_some()) {
        auto const &[doing, what, why] = *outcome.failure;
        auto _ = ort::debug_line({"sort: ", doing, " ", what, " failed: ", why});
    }
    auto _ = ort::debug_line({"sort: ", app::format_transfer(outcome.bytes, elapsed).view(),
                              ", lines: ", app::format_u64(outcome.kept).view(), " of ",
                              app::format_u64(outcome.lines).view(),
                              ", threads: ", app::format_u64(outcome.threads).view()});
    if (outcome.failure.is_some()) {
        return 1;
    }
    return 0;
}
