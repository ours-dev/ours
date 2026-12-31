/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// sha256sum -- prints the SHA-256 sum of files, and says how fast that went.
///
///   sha256sum /boot/bin/shell               one file
///   sha256sum -r /boot                      every file in a directory
///   sha256sum -j 4 -n 500 /boot/bin/shell   four threads that only compute, for a while
///
///   -r   hash directories, with all that is in them
///   -j   hash on that many threads, 1 to 16; 1 without it
///   -n   hash each file that many times, 1 to 10000, reading it once; 1 without it
///   --   what follows is no option
///
/// The lines are those of other systems' sha256sum, in the order of the paths, whatever -j is. One
/// file is hashed once by one thread: -j helps with several files, or with -n.
///
/// It exits with 0 when all is hashed, 1 when something could not be read or the rounds of -n did
/// not agree, and 2 when the arguments were wrong.
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <string_view>

#include "request.hpp"
#include "sums.hpp"
#include <app/mapped_buffer.hpp>
#include <app/text.hpp>
#include <app/tree_walk.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ort/startup.hpp>
#include <ustl/lazy_init.hpp>

namespace {
/// Every path there may be, and as many arguments that are none.
constexpr auto MAX_ARGUMENTS = 2 * sha256sum::Request::MAX_PATHS;

// Together they are larger than the stack.
constinit ustl::LazyInit<app::TreeWalk> WALK;
constinit ustl::LazyInit<sha256sum::Sums> SUMS;

auto refuse(std::string_view const why) -> int {
    auto _ = ort::debug_line({"sha256sum: ", why});
    auto _ = ort::debug_line("usage: sha256sum [-r] [-j <threads>] [-n <rounds>] <path>...");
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
    auto const request = sha256sum::Request::parse(std::span{arguments}.first(given.size()));
    if (request.is_err()) {
        return refuse(request.unwrap_err());
    }
    auto const vma = ort::take_startup_handle(ours::HandleType::VmaRoot, 0);
    auto const memory = app::MappedBuffer::create(vma, sha256sum::Sums::MEMORY_SIZE);
    if (memory.is_err()) {
        auto _ = ort::debug_line(
            {"sha256sum: no memory to read into: ", ours::to_string(memory.unwrap_err())});
        return 1;
    }

    auto const begun = ours::clock_get_monotonic();
    auto const tally = SUMS.init(*request, *WALK.init(), memory->bytes(), vma)->run();
    auto const elapsed = ours::clock_get_monotonic() - begun;
    auto _ = ort::debug_line({"sha256sum: ", app::format_transfer(tally.bytes, elapsed).view(),
                              ", files: ", app::format_u64(tally.files).view(),
                              ", threads: ", app::format_u64(tally.threads).view()});
    if (tally.has_failed) {
        return 1;
    }
    return 0;
}
