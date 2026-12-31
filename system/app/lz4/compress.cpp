/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>

#include "files.hpp"
#include "run.hpp"
#include <app/mapped_buffer.hpp>
#include <ustl/collections/static_vec.hpp>
#include <ustl/mem/align.hpp>

namespace lz4 {
namespace {
    using Failure = Outcome::Failure;

    /// A block on its way through a thread.
    struct Block {
        std::span<u8 const> content;

        /// Memory for its word and |content| as it is; of that, what the block takes once packed.
        std::span<u8> packed;

        auto pack(Level const level, std::span<u8> const state) -> void {
            auto const data = packed.subspan(BlockWord::SIZE);
            // A block that would not get shorter has no room here, and is stored.
            auto const size = level.compress(content, state, data.first(content.size() - 1));
            if (size.is_none()) {
                std::ranges::copy(content, data.begin());
            }
            auto const word = BlockWord{.size = size.is_some() ? *size : content.size(),
                                        .is_stored = size.is_none()};
            std::ranges::copy(word.encode(), packed.begin());
            packed = packed.first(BlockWord::SIZE + word.size);
        }
    };

    class Compression final {
      public:
        Compression(Request const &request, Request::Packing const &packing, ours::Uandle const vma)
            : m_packing(packing)
            , m_most_threads(request.threads)
            , m_vma(vma)
            , m_input(request.input)
            , m_output(request.output) {}

        auto run() -> Outcome {
            auto const failure = compress();
            return {.content = m_input.size(),
                    .compressed = m_output.size(),
                    .threads = m_threads,
                    .failure = failure};
        }

      private:
        auto compress() -> ustl::Option<Failure> {
            auto const block_size = m_packing.block_size.bytes();
            auto const batch = batch_of(m_packing.block_size, m_most_threads);
            // Each thread writes all over its own, so none shares a cache line with another.
            auto const state_size = ustl::round_up(m_packing.level.state_size(), usize{64});
            auto const states_size = m_most_threads * state_size;
            auto const packed_size = batch * (BlockWord::SIZE + block_size);
            auto const memory =
                app::MappedBuffer::create(m_vma, states_size + batch * block_size + packed_size);
            if (memory.is_err()) {
                return ustl::some(Failure{.doing = Failure::Doing::GettingMemory,
                                          .why = ours::to_string(memory.unwrap_err())});
            }
            auto const states = memory->bytes().first(states_size);
            auto const room = memory->bytes().subspan(states_size, batch * block_size);
            auto const packed = memory->bytes().subspan(states_size + room.size(), packed_size);

            auto content = m_input.read(room);
            if (content.is_err()) {
                return ustl::some(content.unwrap_err());
            }
            auto const header = Header::encode(m_packing.block_size);
            if (auto const failure = m_output.write(header); failure.is_some()) {
                return failure;
            }
            while (!content->empty()) {
                pack(*content, packed, states);
                for (auto const &block: m_blocks) {
                    if (auto const failure = m_output.write(block.packed); failure.is_some()) {
                        return failure;
                    }
                }
                content = m_input.read(room);
                if (content.is_err()) {
                    return ustl::some(content.unwrap_err());
                }
            }
            auto end = std::array<u8, BlockWord::SIZE + sizeof(u32)>{};
            std::ranges::copy(BlockWord::end().encode(), end.begin());
            std::ranges::copy(encode_u32(m_checksum.finish()), end.begin() + BlockWord::SIZE);
            if (auto const failure = m_output.write(end); failure.is_some()) {
                return failure;
            }
            return m_output.finish();
        }

        /// Makes m_blocks of the batch |content|, in |packed| and with |states| to work in.
        auto pack(std::span<u8 const> const content, std::span<u8> const packed,
                  std::span<u8> const states) -> void {
            auto const block_size = m_packing.block_size.bytes();
            auto const packed_size = BlockWord::SIZE + block_size;
            m_blocks.clear();
            for (auto rest = content; !rest.empty();) {
                auto const size = std::min(block_size, rest.size());
                auto _ = m_blocks.push_back(
                    Block{.content = rest.first(size),
                          .packed = packed.subspan(m_blocks.size() * packed_size, packed_size)});
                rest = rest.subspan(size);
            }
            // The checksum is a chain through all of the content, so it is one task beside the
            // blocks, and the first, for the others to go on meanwhile.
            auto const state_size = states.size() / m_most_threads;
            auto const work = [&](usize const task, usize const worker) {
                if (task == 0) {
                    m_checksum.update(content);
                    return;
                }
                m_blocks[task - 1].pack(m_packing.level,
                                        states.subspan(worker * state_size, state_size));
            };
            auto const threads =
                app::parallel_for(m_vma, 1 + m_blocks.size(), m_most_threads, work);
            m_threads = std::max(m_threads, threads);
        }

        Request::Packing const &m_packing;
        usize m_most_threads;
        ours::Uandle m_vma;
        Input m_input;
        Output m_output;
        ustl::collections::StaticVec<Block, MAX_BATCH> m_blocks{};
        Checksum m_checksum{};
        usize m_threads = 1;
    };
} // namespace

auto compress(Request const &request, Request::Packing const &packing, ours::Uandle const vma)
    -> Outcome {
    return Compression{request, packing, vma}.run();
}
} // namespace lz4
