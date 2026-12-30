/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "copy.hpp"

#include <algorithm>
#include <utility>

#include <app/file.hpp>
#include <fsio/fsio.hpp>

namespace dd {
using ours::Status;
using prot::io::Flags;

namespace {
    using Side = Outcome::Side;
} // namespace

auto copy(Request const &request, std::span<u8> const block) -> Outcome {
    auto outcome = Outcome{};
    auto const fail = [&outcome](Side const side, Status const status) {
        outcome.failure = ustl::some(Outcome::Failure{.side = side, .status = status});
        return outcome;
    };

    auto input = ustl::Option<app::File>{};
    if (auto const *const path = std::get_if<app::Path>(&request.input); path != nullptr) {
        auto opened = app::File::open(path->view(), Flags::PermReadBytes);
        if (opened.is_err()) {
            return fail(Side::Input, opened.unwrap_err());
        }
        input = ustl::some(std::move(opened).unwrap());
    }
    auto const read_next = [&]() -> ustl::Result<usize, Status> {
        auto const left = request.limit - outcome.copied;
        auto const out = block.first(static_cast<usize>(std::min<u64>(block.size(), left)));
        if (input.is_some()) {
            return app::read_block(input->handle(), out);
        }
        ustl::get<Generator>(request.input).fill(outcome.copied, out);
        return ustl::ok(out.size());
    };
    auto size = read_next();
    if (size.is_err()) {
        return fail(Side::Input, size.unwrap_err());
    }

    auto output = ustl::Option<app::File>{};
    if (request.output.is_some()) {
        auto opened =
            app::File::open(request.output->view(),
                            Flags::PermWriteBytes | Flags::FlagMaybeCreate | Flags::FileTruncate);
        if (opened.is_err()) {
            return fail(Side::Output, opened.unwrap_err());
        }
        output = ustl::some(std::move(opened).unwrap());
    }
    while (*size != 0) {
        if (output.is_some()) {
            auto const written = app::write_all(output->handle(), block.first(*size));
            if (written != Status::Ok) {
                return fail(Side::Output, written);
            }
        }
        outcome.copied += *size;
        if (outcome.copied == request.limit) {
            break;
        }
        size = read_next();
        if (size.is_err()) {
            return fail(Side::Input, size.unwrap_err());
        }
    }
    if (output.is_some()) {
        if (auto const closed = output->close(); closed != Status::Ok) {
            return fail(Side::Output, closed);
        }
    }
    return outcome;
}
} // namespace dd
