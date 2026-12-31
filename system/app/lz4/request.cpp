/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "request.hpp"

#include <algorithm>
#include <array>

#include <app/arguments.hpp>
#include <app/parallel.hpp>
#include <app/text.hpp>

namespace lz4 {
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
            constexpr auto UNKNOWN = Why{"the options are -d, -1 to -12, -j and -b"};

            if (letters.empty()) {
                return ustl::some(UNKNOWN);
            }
            auto rest = letters;
            while (!rest.empty()) {
                // A level is all the digits there are.
                auto const digits = std::min(rest.find_first_not_of("0123456789"), rest.size());
                if (digits != 0) {
                    auto const level = m_arguments.number(rest.substr(0, digits), Level::MAX);
                    if (level.is_none()) {
                        return ustl::some(UNKNOWN);
                    }
                    m_level = ustl::some(Level{*level});
                    rest.remove_prefix(digits);
                    continue;
                }
                auto const letter = rest.front();
                rest.remove_prefix(1);
                if (letter == 'd') {
                    m_decompresses = true;
                } else if (letter == 'j') {
                    return take_threads(rest);
                } else if (letter == 'b') {
                    return take_block_size(rest);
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

        auto take_block_size(std::string_view const attached) -> ustl::Option<Why> {
            constexpr auto WRONG = Why{"-b takes 64K, 256K, 1M or 4M"};

            auto const text = m_arguments.value(attached);
            if (text.is_none()) {
                return ustl::some(WRONG);
            }
            auto const bytes = app::parse_byte_size(*text);
            if (bytes.is_none()) {
                return ustl::some(WRONG);
            }
            m_block_size = BlockSize::from_bytes(*bytes);
            if (m_block_size.is_none()) {
                return ustl::some(WRONG);
            }
            return ustl::NONE;
        }

        auto request() const -> ustl::Result<Request, Why> {
            if (m_decompresses && (m_level.is_some() || m_block_size.is_some())) {
                return ustl::err(
                    Why{"-d takes no level and no -b, since the file says what it needs"});
            }
            if (m_num_names != m_names.size()) {
                return ustl::err(Why{"one input and one output are needed"});
            }
            auto const input = app::Path::parse(m_names[0]);
            auto const output = app::Path::parse(m_names[1]);
            if (input.is_err() || output.is_err()) {
                static_assert(fsio::MAX_PATH_LENGTH == 1024);
                return ustl::err(Why{"a path starts with / and has at most 1024 characters"});
            }
            if (input->view() == output->view()) {
                return ustl::err(Why{"the input and the output are the same"});
            }
            auto packing = ustl::Option<Request::Packing>{};
            if (!m_decompresses) {
                packing = ustl::some(Request::Packing{
                    .level = m_level.is_some() ? *m_level : Level{},
                    .block_size = m_block_size.is_some() ? *m_block_size : BlockSize::DEFAULT});
            }
            return ustl::ok(Request{
                .input = *input, .output = *output, .packing = packing, .threads = m_threads});
        }

        app::Arguments m_arguments;
        std::array<std::string_view, 2> m_names{};
        /// How many there were, which may be more than are kept.
        usize m_num_names = 0;
        bool m_decompresses = false;
        ustl::Option<Level> m_level{};
        ustl::Option<BlockSize> m_block_size{};
        usize m_threads = 1;
    };
} // namespace

auto Request::parse(std::span<std::string_view const> const args) -> ustl::Result<Request, Why> {
    return Parser{args}.run();
}
} // namespace lz4
