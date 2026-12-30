/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "request.hpp"

#include <ours/types.hpp>

#include <array>

namespace cp {
auto Request::parse(std::span<std::string_view const> const args)
    -> ustl::Result<Request, std::string_view> {
    using Why = std::string_view;

    auto recursive = false;
    auto names = std::array<std::string_view, 2>{};
    auto given = usize{0};
    for (auto const arg: args) {
        if (arg == "-r") {
            recursive = true;
        } else if (arg.starts_with('-')) {
            return ustl::err(Why{"the only option is -r"});
        } else {
            if (given < names.size()) {
                names[given] = arg;
            }
            given += 1;
        }
    }
    if (given != names.size()) {
        return ustl::err(Why{"one source and one target are needed"});
    }
    auto const source = app::Path::parse(names[0]);
    auto const target = app::Path::parse(names[1]);
    if (source.is_err() || target.is_err()) {
        static_assert(fsio::MAX_PATH_LENGTH == 1024);
        return ustl::err(Why{"a path starts with / and has at most 1024 characters"});
    }
    return ustl::ok(Request{.source = *source, .target = *target, .recursive = recursive});
}
} // namespace cp
