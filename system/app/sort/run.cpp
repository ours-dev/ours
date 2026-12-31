/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "run.hpp"

#include <algorithm>
#include <span>
#include <string_view>

#include "sorted_lines.hpp"
#include <app/mapped_buffer.hpp>
#include <app/text.hpp>
#include <ort/debug.hpp>

namespace sort {
namespace {
    using app::Failure;

    /// What goes to a file, put together in blocks: a call for each line would take longer than
    /// sorting them.
    class BlockWriter final {
      public:
        /// Writes to |output| from |block|, both of which outlive this object.
        BlockWriter(app::Output &output, std::span<u8> const block)
            : m_output(output), m_block(block) {}

        /// Puts |text| after what is there, and returns what went wrong with writing that.
        [[nodiscard]]
        auto put(std::string_view const text) -> ustl::Option<Failure> {
            for (auto rest = text; !rest.empty();) {
                auto const part = rest.substr(0, m_block.size() - m_used);
                std::ranges::copy(part, m_block.begin() + static_cast<isize>(m_used));
                m_used += part.size();
                rest.remove_prefix(part.size());
                if (m_used == m_block.size()) {
                    if (auto const failure = flush(); failure.is_some()) {
                        return failure;
                    }
                }
            }
            return ustl::NONE;
        }

        /// Writes what is left and closes the file, and returns what went wrong.
        [[nodiscard]]
        auto finish() -> ustl::Option<Failure> {
            if (auto const failure = flush(); failure.is_some()) {
                return failure;
            }
            return m_output.finish();
        }

      private:
        [[nodiscard]]
        auto flush() -> ustl::Option<Failure> {
            auto const bytes = m_block.first(m_used);
            m_used = 0;
            return m_output.write(bytes);
        }

        app::Output &m_output;
        std::span<u8> m_block;
        usize m_used = 0;
    };

    class Run final {
      public:
        Run(Request const &request, usize const max_size, ours::Uandle const vma)
            : m_request(request), m_max_size(max_size), m_vma(vma) {}

        auto whole() -> Outcome {
            m_outcome.failure = sort();
            return m_outcome;
        }

      private:
        static constexpr auto BLOCK_SIZE = usize{256} << 10;

        auto sort() -> ustl::Option<Failure> {
            // One byte more than a file may have says that it has more.
            auto const text_room = m_max_size + 1;
            auto const memory = app::MappedBuffer::create(m_vma, text_room + BLOCK_SIZE);
            if (memory.is_err()) {
                return ustl::some(Failure::getting_memory(memory.unwrap_err()));
            }
            auto const text = read(memory->bytes().first(text_room));
            if (text.is_err()) {
                return ustl::some(text.unwrap_err());
            }
            auto const order = Order{*text, m_request.rules};
            auto const sorted = SortedLines::create(*text, order, m_request.threads, m_vma);
            if (sorted.is_err()) {
                return ustl::some(Failure::getting_memory(sorted.unwrap_err()));
            }
            m_outcome.lines = sorted->num_found();
            m_outcome.kept = sorted->lines().size();
            m_outcome.threads = sorted->threads();
            if (m_request.output.is_none()) {
                print(order, sorted->lines());
                return ustl::NONE;
            }
            return write(order, sorted->lines(), *m_request.output,
                         memory->bytes().subspan(text_room, BLOCK_SIZE));
        }

        /// Reads the input into |room|, and closes it, since it may be the output too.
        auto read(std::span<u8> const room) -> ustl::Result<std::string_view, Failure> {
            auto input = app::Input{m_request.input};
            auto const text = input.read(room);
            if (text.is_err()) {
                return ustl::err(text.unwrap_err());
            }
            m_outcome.bytes = input.size();
            if (text->size() > m_max_size) {
                return ustl::err(
                    Failure::reading(m_request.input, "it is too large to sort in memory"));
            }
            return ustl::ok(
                std::string_view{reinterpret_cast<char const *>(text->data()), text->size()});
        }

        static auto write(Order const &order, std::span<Line const> const lines,
                          app::Path const &path, std::span<u8> const block)
            -> ustl::Option<Failure> {
            auto output = app::Output{path};
            auto writer = BlockWriter{output, block};
            for (auto const &line: lines) {
                for (auto const text: {order.text_of(line), std::string_view{"\n"}}) {
                    if (auto const failure = writer.put(text); failure.is_some()) {
                        return failure;
                    }
                }
            }
            return writer.finish();
        }

        static auto print(Order const &order, std::span<Line const> const lines) -> void {
            constexpr auto MAX_SHOWN = usize{1024};

            auto binary_lines = usize{0};
            for (auto const &line: lines) {
                auto const text = order.text_of(line);
                auto const shown = text.substr(0, MAX_SHOWN);
                if (!app::is_printable(shown)) {
                    binary_lines += 1;
                    continue;
                }
                auto const more =
                    shown.size() < text.size() ? std::string_view{"..."} : std::string_view{};
                auto _ = ort::debug_line({shown, more});
            }
            if (binary_lines != 0) {
                auto _ = ort::debug_line(
                    {"sort: binary lines, not shown: ", app::format_u64(binary_lines).view()});
            }
        }

        Request const &m_request;
        usize m_max_size;
        ours::Uandle m_vma;
        Outcome m_outcome{};
    };
} // namespace

auto run(Request const &request, usize const max_size, ours::Uandle const vma) -> Outcome {
    return Run{request, max_size, vma}.whole();
}
} // namespace sort
