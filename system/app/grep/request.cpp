/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "request.hpp"

#include <utility>

namespace grep {
namespace {
    struct Options {
        bool recursive = false;
        bool counts = false;
        bool numbered = false;
        bool ignore_case = false;
        bool quiet = false;

        /// Sets those |letters| name, and returns whether each names one.
        auto set(std::string_view const letters) -> bool {
            for (auto const letter: letters) {
                switch (letter) {
                    case 'r':
                        recursive = true;
                        break;
                    case 'c':
                        counts = true;
                        break;
                    case 'n':
                        numbered = true;
                        break;
                    case 'i':
                        ignore_case = true;
                        break;
                    case 'q':
                        quiet = true;
                        break;
                    default:
                        return false;
                }
            }
            return !letters.empty();
        }

        [[nodiscard]]
        auto show() const -> Request::Show {
            if (quiet) {
                return Request::Show::Nothing;
            }
            if (counts) {
                return Request::Show::Counts;
            }
            return Request::Show::Lines;
        }
    };
} // namespace

auto Request::parse(std::span<std::string_view const> const args)
    -> ustl::Result<Request, std::string_view> {
    using Why = std::string_view;

    auto options = Options{};
    auto takes_options = true;
    auto text = ustl::Option<std::string_view>{};
    auto paths = decltype(Request::paths){};
    for (auto const arg: args) {
        if (takes_options && arg == "--") {
            takes_options = false;
        } else if (takes_options && arg.starts_with('-')) {
            if (!options.set(arg.substr(1))) {
                return ustl::err(Why{"the options are -r, -c, -n, -i and -q"});
            }
        } else if (text.is_none()) {
            text = ustl::some(arg);
        } else if (paths.push_back(arg).is_err()) {
            return ustl::err(Why{"there are too many paths"});
        }
    }
    if (text.is_none() || paths.empty()) {
        return ustl::err(Why{"a pattern and at least one path are needed"});
    }
    auto const pattern = Pattern::make(*text, options.ignore_case);
    if (pattern.is_none()) {
        static_assert(Pattern::MAX_SIZE == 255);
        return ustl::err(Why{"a pattern has from 1 to 255 characters"});
    }
    return ustl::ok(Request{.pattern = *pattern,
                            .paths = std::move(paths),
                            .recursive = options.recursive,
                            .numbered = options.numbered,
                            .show = options.show()});
}
} // namespace grep
