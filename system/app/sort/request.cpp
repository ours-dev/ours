/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "request.hpp"

#include <array>

#include <app/arguments.hpp>
#include <app/parallel.hpp>

namespace sort {
namespace {
    using Why = std::string_view;

    /// Goes through the arguments and makes a request of them.
    class Parser final {
      public:
        explicit Parser(std::span<std::string_view const> const args) : m_arguments(args) {}

        auto run() -> ustl::Result<Request, Why> {
            for (auto arg = m_arguments.next(); arg.is_some(); arg = m_arguments.next()) {
                if (arg->starts_with('-')) {
                    if (auto const why = take_options(arg->substr(1)); why.is_some()) {
                        return ustl::err(*why);
                    }
                    continue;
                }
                if (m_num_names < m_names.size()) {
                    m_names[m_num_names] = *arg;
                }
                m_num_names += 1;
            }
            return request();
        }

      private:
        /// Takes the options one argument has after its '-', and returns what is wrong with them.
        auto take_options(std::string_view const letters) -> ustl::Option<Why> {
            constexpr auto UNKNOWN = Why{"the options are -r, -u, -n and -j"};

            if (letters.empty()) {
                return ustl::some(UNKNOWN);
            }
            for (auto rest = letters; !rest.empty();) {
                auto const letter = rest.front();
                rest.remove_prefix(1);
                if (letter == 'r') {
                    m_rules.reversed = true;
                } else if (letter == 'u') {
                    m_rules.unique = true;
                } else if (letter == 'n') {
                    m_rules.by_number = true;
                } else if (letter == 'j') {
                    return take_threads(rest);
                } else {
                    return ustl::some(UNKNOWN);
                }
            }
            return ustl::NONE;
        }

        auto take_threads(std::string_view const attached) -> ustl::Option<Why> {
            static_assert(app::MAX_WORKERS == 16);
            auto const threads = m_arguments.number(attached, app::MAX_WORKERS);
            if (threads.is_none()) {
                return ustl::some(Why{"-j takes a number of threads from 1 to 16"});
            }
            m_threads = *threads;
            return ustl::NONE;
        }

        auto request() const -> ustl::Result<Request, Why> {
            static_assert(fsio::MAX_PATH_LENGTH == 1024);
            constexpr auto NO_PATH = Why{"a path starts with / and has at most 1024 characters"};

            if (m_num_names == 0 || m_num_names > m_names.size()) {
                return ustl::err(Why{"one input is needed, and at most one output"});
            }
            auto const input = app::Path::parse(m_names[0]);
            if (input.is_err()) {
                return ustl::err(NO_PATH);
            }
            auto output = ustl::Option<app::Path>{};
            if (m_num_names == 2) {
                auto const path = app::Path::parse(m_names[1]);
                if (path.is_err()) {
                    return ustl::err(NO_PATH);
                }
                output = ustl::some(*path);
            }
            return ustl::ok(
                Request{.input = *input, .output = output, .rules = m_rules, .threads = m_threads});
        }

        app::Arguments m_arguments;
        std::array<std::string_view, 2> m_names{};
        /// How many there were, which may be more than are kept.
        usize m_num_names = 0;
        Order::Rules m_rules{};
        usize m_threads = 1;
    };
} // namespace

auto Request::parse(std::span<std::string_view const> const args) -> ustl::Result<Request, Why> {
    return Parser{args}.run();
}
} // namespace sort
