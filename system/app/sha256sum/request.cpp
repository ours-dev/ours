/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "request.hpp"

#include <utility>

#include <app/parallel.hpp>
#include <app/text.hpp>
#include <ustl/option.hpp>

namespace sha256sum {
namespace {
    using Why = std::string_view;

    /// Goes through the arguments and fills a request from them.
    class Parser final {
      public:
        explicit Parser(std::span<std::string_view const> const args) : m_rest(args) {}

        auto run() -> ustl::Result<Request, Why> {
            auto takes_options = true;
            for (auto arg = next(); arg.is_some(); arg = next()) {
                if (takes_options && *arg == "--") {
                    takes_options = false;
                } else if (takes_options && arg->starts_with('-')) {
                    if (auto const why = take_options(arg->substr(1)); why.is_some()) {
                        return ustl::err(*why);
                    }
                } else if (m_request.paths.push_back(*arg).is_err()) {
                    return ustl::err(Why{"there are too many paths"});
                }
            }
            if (m_request.paths.empty()) {
                return ustl::err(Why{"at least one path is needed"});
            }
            return ustl::ok(std::move(m_request));
        }

      private:
        auto next() -> ustl::Option<std::string_view> {
            if (m_rest.empty()) {
                return ustl::NONE;
            }
            auto const arg = m_rest.front();
            m_rest = m_rest.subspan(1);
            return ustl::some(arg);
        }

        /// Takes the options one argument has after its '-', and returns what is wrong with them.
        auto take_options(std::string_view const letters) -> ustl::Option<Why> {
            constexpr auto UNKNOWN = Why{"the options are -r, -j and -n"};

            if (letters.empty()) {
                return ustl::some(UNKNOWN);
            }
            for (auto at = usize{0}; at < letters.size(); ++at) {
                auto const rest = letters.substr(at + 1);
                switch (letters[at]) {
                    case 'r':
                        m_request.recursive = true;
                        break;
                    case 'j': {
                        static_assert(app::MAX_WORKERS == 16);
                        auto const threads = number_in(rest, app::MAX_WORKERS);
                        if (threads.is_none()) {
                            return ustl::some(Why{"-j takes a number of threads from 1 to 16"});
                        }
                        m_request.threads = *threads;
                        return ustl::NONE;
                    }
                    case 'n': {
                        static_assert(Request::MAX_ROUNDS == 10'000);
                        auto const rounds = number_in(rest, Request::MAX_ROUNDS);
                        if (rounds.is_none()) {
                            return ustl::some(Why{"-n takes a number of rounds from 1 to 10000"});
                        }
                        m_request.rounds = *rounds;
                        return ustl::NONE;
                    }
                    default:
                        return ustl::some(UNKNOWN);
                }
            }
            return ustl::NONE;
        }

        /// The number of an option that |attached| comes right after, or the next argument when
        /// that is empty: from 1 to |most|, or NONE.
        auto number_in(std::string_view const attached, usize const most) -> ustl::Option<usize> {
            auto const text = attached.empty() ? next() : ustl::some(attached);
            if (text.is_none()) {
                return ustl::NONE;
            }
            auto const number = app::parse_u64(*text);
            if (number.is_none() || *number == 0 || *number > most) {
                return ustl::NONE;
            }
            return ustl::some(static_cast<usize>(*number));
        }

        std::span<std::string_view const> m_rest;
        Request m_request{};
    };
} // namespace

auto Request::parse(std::span<std::string_view const> const args)
    -> ustl::Result<Request, std::string_view> {
    return Parser{args}.run();
}
} // namespace sha256sum
