/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "request.hpp"

#include <array>

namespace dd {
namespace {
    using Kind = Generator::Kind;
    using Input = decltype(Request::input);
    using Why = std::string_view;

    struct Word {
        std::string_view name;
        Kind kind;
    };

    /// What in= can be besides a path.
    constexpr auto WORDS = std::array{
        Word{.name = "zero", .kind = Kind::Zero},
        Word{.name = "pattern", .kind = Kind::Pattern},
        Word{.name = "lines", .kind = Kind::Lines},
    };

    /// The operands as they were given.
    struct Operands {
        ustl::Option<std::string_view> in = ustl::NONE;
        ustl::Option<std::string_view> out = ustl::NONE;
        ustl::Option<u64> count = ustl::NONE;
        ustl::Option<u64> seed = ustl::NONE;
        usize block_size = 4096;
    };

    auto read_operands(std::span<std::string_view const> const args)
        -> ustl::Result<Operands, Why> {
        auto operands = Operands{};
        for (auto const arg: args) {
            // Up to and with the '=', or nothing when there is none.
            auto const name = arg.substr(0, arg.find('=') + 1);
            auto const value = arg.substr(name.size());
            if (name == "in=") {
                operands.in = ustl::some(value);
            } else if (name == "out=") {
                operands.out = ustl::some(value);
            } else if (name == "bs=") {
                auto const size = app::parse_byte_size(value);
                if (size.is_none() || *size == 0 || *size > MAX_BLOCK_SIZE) {
                    return ustl::err(Why{"bs= is from 1 to 1M"});
                }
                operands.block_size = static_cast<usize>(*size);
            } else if (name == "count=") {
                operands.count = app::parse_u64(value);
                if (operands.count.is_none()) {
                    return ustl::err(Why{"count= is a number"});
                }
            } else if (name == "seed=") {
                operands.seed = app::parse_u64(value);
                if (operands.seed.is_none()) {
                    return ustl::err(Why{"seed= is a number"});
                }
            } else {
                return ustl::err(Why{"the operands are in=, out=, bs=, count= and seed="});
            }
        }
        return ustl::ok(operands);
    }

    auto file_input(Operands const &operands) -> ustl::Result<Input, Why> {
        auto const path = app::Path::parse(*operands.in);
        if (path.is_err()) {
            return ustl::err(Why{"in= is a path from /, zero, pattern or lines"});
        }
        if (operands.seed.is_some()) {
            return ustl::err(Why{"seed= goes with pattern or lines"});
        }
        return ustl::ok(Input{*path});
    }

    auto made_up_input(Kind const kind, Operands const &operands) -> ustl::Result<Input, Why> {
        if (operands.count.is_none()) {
            return ustl::err(Why{"zero, pattern and lines have no end: count= is needed"});
        }
        if (operands.seed.is_none()) {
            return ustl::ok(Input{Generator{kind, 0}});
        }
        if (kind == Kind::Zero) {
            return ustl::err(Why{"seed= goes with pattern or lines"});
        }
        return ustl::ok(Input{Generator{kind, *operands.seed}});
    }

    auto input_of(Operands const &operands) -> ustl::Result<Input, Why> {
        for (auto const &word: WORDS) {
            if (word.name == *operands.in) {
                return made_up_input(word.kind, operands);
            }
        }
        return file_input(operands);
    }

    auto output_of(Operands const &operands) -> ustl::Result<ustl::Option<app::Path>, Why> {
        if (*operands.out == "null") {
            return ustl::ok(ustl::Option<app::Path>{});
        }
        auto const path = app::Path::parse(*operands.out);
        if (path.is_err()) {
            return ustl::err(Why{"out= is a path from / or null"});
        }
        return ustl::ok(ustl::some(*path));
    }

    auto limit_of(Operands const &operands) -> ustl::Result<u64, Why> {
        if (operands.count.is_none()) {
            return ustl::ok(app::MAX_RATED_BYTES);
        }
        if (*operands.count > app::MAX_RATED_BYTES / operands.block_size) {
            return ustl::err(Why{"bs= times count= is at most 1 PiB"});
        }
        return ustl::ok(*operands.count * operands.block_size);
    }

    auto is_same_file(Input const &input, ustl::Option<app::Path> const &output) -> bool {
        auto const *const path = std::get_if<app::Path>(&input);
        return path != nullptr && output.is_some() && path->view() == output->view();
    }
} // namespace

auto Request::parse(std::span<std::string_view const> const args) -> ustl::Result<Request, Why> {
    auto const operands = read_operands(args);
    if (operands.is_err()) {
        return ustl::err(operands.unwrap_err());
    }
    if (operands->in.is_none() || operands->out.is_none()) {
        return ustl::err(Why{"in= and out= are both needed"});
    }
    auto const input = input_of(*operands);
    if (input.is_err()) {
        return ustl::err(input.unwrap_err());
    }
    auto const output = output_of(*operands);
    if (output.is_err()) {
        return ustl::err(output.unwrap_err());
    }
    if (is_same_file(*input, *output)) {
        return ustl::err(Why{"in= and out= are the same file"});
    }
    auto const limit = limit_of(*operands);
    if (limit.is_err()) {
        return ustl::err(limit.unwrap_err());
    }
    return ustl::ok(Request{
        .input = *input, .output = *output, .block_size = operands->block_size, .limit = *limit});
}
} // namespace dd
