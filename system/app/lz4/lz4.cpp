/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// lz4 -- compresses a file, or decompresses one, and says how fast that went.
///
///   lz4 /boot/bin/shell /vfs/tmp/shell.lz4          compresses a file
///   lz4 -9 -j 4 /vfs/tmp/text /vfs/tmp/text.lz4     better, on four threads
///   lz4 -d -j 4 /vfs/tmp/text.lz4 /vfs/tmp/text     gives it back
///
///   -d         decompress
///   -1 to -12  how hard to look for what repeats: 1, the fastest, when not given
///   -j         work on that many threads, 1 to 16; 1 without it
///   -b         compress blocks of 64K, 256K, 1M or 4M, each by itself; 256K without it
///
/// The files are frames as other systems' lz4 writes and reads them, the same whatever -j is. The
/// output is made or emptied first. A file no longer than a block is work for one thread.
///
/// It exits with 0 when all went well, 1 when something could not be read or written or was no
/// whole frame, and 2 when the arguments were wrong.
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <string_view>

#include "request.hpp"
#include "run.hpp"
#include <app/parallel.hpp>
#include <app/text.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ort/startup.hpp>

namespace {
/// More than there are arguments, for those given twice.
constexpr auto MAX_ARGUMENTS = usize{16};

static_assert(LZ4_STACK_SIZE == app::WORKER_STACK_SIZE);

auto refuse(std::string_view const why) -> int {
    auto _ = ort::debug_line({"lz4: ", why});
    auto _ = ort::debug_line("usage: lz4 [-d] [-1..-12] [-j <threads>] [-b <64K|256K|1M|4M>] "
                             "<input> <output>");
    return 2;
}

auto run(lz4::Request const &request, ours::Uandle const vma) -> lz4::Outcome {
    if (request.packing.is_some()) {
        return lz4::compress(request, *request.packing, vma);
    }
    return lz4::decompress(request, vma);
}

auto report(lz4::Request const &request, lz4::Outcome::Failure const &failure) -> void {
    using Doing = lz4::Outcome::Failure::Doing;

    switch (failure.doing) {
        case Doing::Reading: {
            auto _ =
                ort::debug_line({"lz4: reading ", request.input.view(), " failed: ", failure.why});
            return;
        }
        case Doing::Writing: {
            auto _ =
                ort::debug_line({"lz4: writing ", request.output.view(), " failed: ", failure.why});
            return;
        }
        case Doing::GettingMemory: {
            auto _ = ort::debug_line({"lz4: no memory to work in: ", failure.why});
            return;
        }
    }
}
} // namespace

auto main(int const argc, char **const argv) -> int {
    auto const given = std::span{argv, static_cast<usize>(argc)} | std::views::drop(1);
    auto arguments = std::array<std::string_view, MAX_ARGUMENTS>{};
    if (given.size() > arguments.size()) {
        return refuse("too many arguments");
    }
    std::ranges::copy(given, arguments.begin());
    auto const request = lz4::Request::parse(std::span{arguments}.first(given.size()));
    if (request.is_err()) {
        return refuse(request.unwrap_err());
    }

    auto const vma = ort::take_startup_handle(ours::HandleType::VmaRoot, 0);
    auto const begun = ours::clock_get_monotonic();
    auto const outcome = run(*request, vma);
    auto const elapsed = ours::clock_get_monotonic() - begun;
    if (outcome.failure.is_some()) {
        report(*request, *outcome.failure);
    }
    // The rate is of the content in both directions, so that it can be compared.
    auto _ = ort::debug_line({"lz4: ", app::format_transfer(outcome.content, elapsed).view(),
                              ", compressed: ", app::format_u64(outcome.compressed).view(),
                              " bytes, threads: ", app::format_u64(outcome.threads).view()});
    if (outcome.failure.is_some()) {
        return 1;
    }
    return 0;
}
