/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <algorithm>
#include <array>

#include "files.hpp"
#include "run.hpp"
#include <app/mapped_buffer.hpp>
#include <ustl/collections/static_vec.hpp>

namespace lz4 {
namespace {
    using Failure = Outcome::Failure;

    /// The input is not what it has to be.
    auto wrong(std::string_view const why) -> Failure {
        return {.doing = Failure::Doing::Reading, .why = why};
    }

    constexpr auto CUT_SHORT = std::string_view{"it ends before its frame does"};
    constexpr auto DAMAGED_BLOCK = std::string_view{"a block of its frame is damaged"};

    /// A block on its way through a thread.
    struct Block {
        std::span<u8 const> data;
        bool is_stored;

        /// Of |data|, when the frame has one.
        ustl::Option<u32> checksum;

        /// Memory for the content.
        std::span<u8> room;

        /// Once unpacked, in |room| or |data|; NONE when the block is damaged.
        ustl::Option<std::span<u8 const>> content{};

        auto unpack() -> void {
            if (checksum.is_some() && *checksum != Checksum::of(data)) {
                return;
            }
            if (is_stored) {
                content = ustl::some(data);
                return;
            }
            if (auto const size = decompress(data, room); size.is_some()) {
                content = ustl::some(std::span<u8 const>{room.first(*size)});
            }
        }
    };

    class Decompression final {
      public:
        Decompression(Request const &request, ours::Uandle const vma)
            : m_most_threads(request.threads)
            , m_vma(vma)
            , m_input(request.input)
            , m_output(request.output) {}

        auto run() -> Outcome {
            auto const failure = decompress_all();
            return {.content = m_output.size(),
                    .compressed = m_input.size(),
                    .threads = m_threads,
                    .failure = failure};
        }

      private:
        auto decompress_all() -> ustl::Option<Failure> {
            auto const header = read_header();
            if (header.is_err()) {
                return ustl::some(header.unwrap_err());
            }
            auto const batch = batch_of(header->block_size, m_most_threads);
            auto const block_size = header->block_size.bytes();
            auto const memory =
                app::MappedBuffer::create(m_vma, batch * (block_size + MAX_TAIL + block_size));
            if (memory.is_err()) {
                return ustl::some(Failure{.doing = Failure::Doing::GettingMemory,
                                          .why = ours::to_string(memory.unwrap_err())});
            }
            auto const data = memory->bytes().first(batch * (block_size + MAX_TAIL));
            auto const room = memory->bytes().subspan(data.size(), batch * block_size);

            auto start = std::array<u8, BlockWord::SIZE>{};
            if (auto const failure = read_all_of(start); failure.is_some()) {
                return failure;
            }
            auto next = BlockWord::decode(start);
            while (!next.is_end()) {
                auto const after = read_batch(*header, next, data, room);
                if (after.is_err()) {
                    return ustl::some(after.unwrap_err());
                }
                next = *after;
                if (auto const failure = unpack(); failure.is_some()) {
                    return failure;
                }
            }
            if (auto const failure = check_end(*header); failure.is_some()) {
                return failure;
            }
            return m_output.finish();
        }

        /// Fills |memory| from the input, or returns what is wrong.
        auto read_all_of(std::span<u8> const memory) -> ustl::Option<Failure> {
            auto const read = m_input.read(memory);
            if (read.is_err()) {
                return ustl::some(read.unwrap_err());
            }
            if (read->size() != memory.size()) {
                return ustl::some(wrong(CUT_SHORT));
            }
            return ustl::NONE;
        }

        auto read_header() -> ustl::Result<Header, Failure> {
            auto memory = std::array<u8, Header::MAX_SIZE>{};
            auto const start = m_input.read(std::span{memory}.first<Header::MIN_SIZE>());
            if (start.is_err()) {
                return ustl::err(start.unwrap_err());
            }
            auto size = start->size();
            if (size == Header::MIN_SIZE) {
                auto const whole_size = Header::whole_size(start->first<Header::MIN_SIZE>());
                auto const rest = m_input.read(std::span{memory}.subspan(size, whole_size - size));
                if (rest.is_err()) {
                    return ustl::err(rest.unwrap_err());
                }
                size += rest->size();
            }
            auto const header = Header::parse(std::span{memory}.first(size));
            if (header.is_err()) {
                return ustl::err(wrong(header.unwrap_err()));
            }
            return ustl::ok(*header);
        }

        /// Reads the blocks from the one |next| is the word of until m_blocks is a batch or the
        /// frame ends, each into its part of |data| and with its part of |room|, and returns the
        /// word after them.
        auto read_batch(Header const &header, BlockWord next, std::span<u8> const data,
                        std::span<u8> const room) -> ustl::Result<BlockWord, Failure> {
            auto const block_size = header.block_size.bytes();
            auto const batch = room.size() / block_size;
            m_blocks.clear();
            while (!next.is_end() && m_blocks.size() < batch) {
                if (next.size > block_size) {
                    return ustl::err(wrong(DAMAGED_BLOCK));
                }
                // With the data comes what is after it, to read once for each block.
                auto const index = m_blocks.size();
                auto const checksum_size = header.has_block_checksums ? sizeof(u32) : usize{0};
                auto const memory = data.subspan(index * (block_size + MAX_TAIL),
                                                 next.size + checksum_size + BlockWord::SIZE);
                if (auto const failure = read_all_of(memory); failure.is_some()) {
                    return ustl::err(*failure);
                }
                auto checksum = ustl::Option<u32>{};
                if (header.has_block_checksums) {
                    checksum = ustl::some(decode_u32(memory.subspan(next.size).first<4>()));
                }
                auto _ =
                    m_blocks.push_back(Block{.data = memory.first(next.size),
                                             .is_stored = next.is_stored,
                                             .checksum = checksum,
                                             .room = room.subspan(index * block_size, block_size)});
                next = BlockWord::decode(memory.last<BlockWord::SIZE>());
            }
            return ustl::ok(next);
        }

        /// Unpacks m_blocks and writes their content, once all of them are right.
        auto unpack() -> ustl::Option<Failure> {
            auto const work = [this](usize const task, usize) { m_blocks[task].unpack(); };
            auto const threads = app::parallel_for(m_vma, m_blocks.size(), m_most_threads, work);
            m_threads = std::max(m_threads, threads);
            if (std::ranges::any_of(m_blocks,
                                    [](Block const &block) { return block.content.is_none(); })) {
                return ustl::some(wrong(DAMAGED_BLOCK));
            }
            for (auto const &block: m_blocks) {
                m_checksum.update(*block.content);
                if (auto const failure = m_output.write(*block.content); failure.is_some()) {
                    return failure;
                }
            }
            return ustl::NONE;
        }

        /// Reads what is after the end mark, and returns what is wrong with that or, by it, with
        /// the content.
        auto check_end(Header const &header) -> ustl::Option<Failure> {
            if (header.has_content_checksum) {
                auto checksum = std::array<u8, sizeof(u32)>{};
                if (auto const failure = read_all_of(checksum); failure.is_some()) {
                    return failure;
                }
                if (decode_u32(checksum) != m_checksum.finish()) {
                    return ustl::some(wrong("its content is not what its checksum says"));
                }
            }
            if (header.content_size.is_some() && *header.content_size != m_output.size()) {
                return ustl::some(wrong("its content is not as long as its header says"));
            }
            auto after = std::array<u8, 1>{};
            auto const read = m_input.read(after);
            if (read.is_err()) {
                return ustl::some(read.unwrap_err());
            }
            if (!read->empty()) {
                return ustl::some(wrong("it goes on after its frame"));
            }
            return ustl::NONE;
        }

        /// What can come after the data of a block: a checksum, and the next word.
        static constexpr auto MAX_TAIL = sizeof(u32) + BlockWord::SIZE;

        usize m_most_threads;
        ours::Uandle m_vma;
        Input m_input;
        Output m_output;
        ustl::collections::StaticVec<Block, MAX_BATCH> m_blocks{};
        Checksum m_checksum{};
        usize m_threads = 1;
    };
} // namespace

auto decompress(Request const &request, ours::Uandle const vma) -> Outcome {
    return Decompression{request, vma}.run();
}
} // namespace lz4
