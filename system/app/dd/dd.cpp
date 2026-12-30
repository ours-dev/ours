/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// dd -- copies a file a block at a time and says how fast that went, or makes up the data itself.
///
///   dd in=/boot/bin/dd out=/vfs/tmp/dd          copies a file
///   dd in=lines out=/vfs/tmp/text count=256     makes a file of 1 MiB of text
///   dd in=/vfs/tmp/text out=null bs=64K         reads a file and drops it
///
///   in=     a path, or one of zero (zero bytes), pattern (bytes nothing compresses) and lines
///           (lines of 64 bytes, with a key to sort by and words that repeat)
///   out=    a path, whose file is made or emptied first, or null
///   bs=     the size of a block, up to 1M; 4096 when not given
///   count=  how many blocks at most; needed when in= is not a path
///   seed=   a number that gives other data, for pattern and lines
///
/// It exits with 0 when all of it was copied, 1 when something failed, and 2 when the operands were
/// wrong.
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
#include <app/mapped_buffer.hpp>
#include <app/text.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ort/startup.hpp>

namespace {
/// More than there are operands, for those given twice.
constexpr auto MAX_OPERANDS = usize{16};

auto refuse(std::string_view const why) -> int {
    auto _ = ort::debug_line({"dd: ", why});
    auto _ = ort::debug_line("usage: dd in=<path|zero|pattern|lines> out=<path|null> [bs=<size>] "
                             "[count=<blocks>] [seed=<number>]");
    return 2;
}

auto report(dd::Outcome const &outcome, ours::Instant const elapsed) -> void {
    if (outcome.failure.is_some()) {
        auto const doing = outcome.failure->side == dd::Outcome::Side::Input
                               ? std::string_view{"reading in="}
                               : std::string_view{"writing out="};
        auto _ =
            ort::debug_line({"dd: ", doing, " failed: ", ours::to_string(outcome.failure->status)});
    }
    auto _ = ort::debug_line({"dd: ", app::format_u64(outcome.copied).view(), " bytes in ",
                              app::format_u64(static_cast<u64>(elapsed) / 1'000'000).view(),
                              " ms, ", app::format_rate(outcome.copied, elapsed).view()});
}
} // namespace

auto main(int const argc, char **const argv) -> int {
    auto const given = std::span{argv, static_cast<usize>(argc)} | std::views::drop(1);
    auto operands = std::array<std::string_view, MAX_OPERANDS>{};
    if (given.size() > operands.size()) {
        return refuse("too many operands");
    }
    std::ranges::copy(given, operands.begin());
    auto const request = dd::Request::parse(std::span{operands}.first(given.size()));
    if (request.is_err()) {
        return refuse(request.unwrap_err());
    }

    auto const vma = ort::take_startup_handle(ours::HandleType::VmaRoot, 0);
    auto const buffer = app::MappedBuffer::create(vma, request->block_size);
    if (buffer.is_err()) {
        auto _ = ort::debug_line(
            {"dd: getting memory for a block failed: ", ours::to_string(buffer.unwrap_err())});
        return 1;
    }
    auto const begun = ours::clock_get_monotonic();
    auto const outcome = dd::copy(*request, buffer->bytes().first(request->block_size));
    report(outcome, ours::clock_get_monotonic() - begun);
    if (outcome.failure.is_some()) {
        return 1;
    }
    return 0;
}
