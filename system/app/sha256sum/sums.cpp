/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "sums.hpp"

#include <algorithm>
#include <atomic>
#include <utility>

#include <app/parallel.hpp>
#include <app/text.hpp>
#include <ort/debug.hpp>
#include <prot/io.hpp>

namespace sha256sum {
using ours::Status;
using prot::io::DirentType;
using prot::io::Flags;

Sums::Sums(Request const &request, app::TreeWalk &walk, std::span<u8> const memory,
           ours::Uandle const vma)
    : m_request(request), m_walk(walk), m_memory(memory), m_vma(vma) {}

auto Sums::run() -> Tally {
    for (auto const name: m_request.paths) {
        add_path(name);
    }
    finish_batch();
    return m_tally;
}

auto Sums::add_path(std::string_view const name) -> void {
    auto const path = app::Path::parse(name);
    if (path.is_err()) {
        leave_out(name, path.unwrap_err());
        return;
    }
    // Between two batches' reads nothing else is in the memory.
    if (!app::is_directory(path->view(), m_memory.first(prot::io::MAX_BUF))) {
        add_file(*path);
    } else if (m_request.recursive) {
        add_tree(*path);
    } else {
        m_tally.has_failed = true;
        auto _ = ort::debug_line({"sha256sum: ", path->view(), " is a directory, which takes -r"});
    }
}

auto Sums::add_tree(app::Path const &root) -> void {
    m_walk.start(root);
    for (;;) {
        auto const next = m_walk.next();
        if (next.is_err()) {
            leave_out(next.unwrap_err().path, next.unwrap_err().status);
        } else if (next->is_none()) {
            return;
        } else if ((*next)->type != DirentType::Directory) {
            // The walk gives paths that are clean already.
            add_file(app::Path::parse((*next)->path).unwrap());
        }
    }
}

auto Sums::add_file(app::Path const &path) -> void {
    if (m_batch.size() == FILES_AT_ONCE) {
        finish_batch();
    }
    auto _ = m_batch.push_back(Slot{.path = path});
}

auto Sums::finish_batch() -> void {
    for (auto blocks = read_blocks(); !blocks.empty(); blocks = read_blocks()) {
        hash_blocks(blocks);
    }
    for (auto const &slot: m_batch) {
        if (slot.progress == Slot::Progress::LeftOut) {
            continue;
        }
        m_tally.files += 1;
        auto _ =
            ort::debug_line({app::format_hex(slot.hash.finish()).view(), "  ", slot.path.view()});
    }
    m_batch.clear();
}

auto Sums::read_blocks() -> Blocks {
    auto blocks = Blocks{};
    for (auto index = usize{0}; index < m_batch.size(); ++index) {
        auto &slot = m_batch[index];
        if (slot.progress == Slot::Progress::Read || slot.progress == Slot::Progress::LeftOut) {
            continue;
        }
        auto const memory = m_memory.subspan(index * BLOCK_SIZE, BLOCK_SIZE);
        if (auto const status = read_block(slot, memory); status != Status::Ok) {
            slot.progress = Slot::Progress::LeftOut;
            slot.file = ustl::NONE;
            leave_out(slot.path.view(), status);
        } else if (!slot.block.empty()) {
            auto _ = blocks.push_back(&slot);
        }
    }
    return blocks;
}

auto Sums::read_block(Slot &slot, std::span<u8> const memory) const -> Status {
    if (slot.progress == Slot::Progress::Unread) {
        auto file = app::File::open(slot.path.view(), Flags::PermReadBytes);
        if (file.is_err()) {
            return file.unwrap_err();
        }
        slot.file = ustl::some(std::move(file).unwrap());
        slot.progress = Slot::Progress::Reading;
    }
    auto const size = app::read_block(slot.file->handle(), memory);
    if (size.is_err()) {
        return size.unwrap_err();
    }
    slot.block = {reinterpret_cast<char const *>(memory.data()), *size};
    if (*size < memory.size()) {
        slot.progress = Slot::Progress::Read;
        slot.file = ustl::NONE;
    }
    return Status::Ok;
}

auto Sums::hash_blocks(Blocks const &blocks) -> void {
    for (auto *const slot: blocks) {
        slot->hash_before = slot->hash;
        m_tally.bytes += u64{slot->block.size()} * m_request.rounds;
    }
    auto const first = [&](usize const task, usize) {
        blocks[task]->hash.update(blocks[task]->block);
    };
    auto const threads = app::parallel_for(m_vma, blocks.size(), m_request.threads, first);

    // A bit for each block whose rounds do not agree.
    static_assert(FILES_AT_ONCE <= 32);
    auto differing = std::atomic<u32>{0};
    auto const again = [&](usize const task, usize) {
        auto const index = task % blocks.size();
        auto const &slot = *blocks[index];
        auto hash = slot.hash_before;
        hash.update(slot.block);
        if (hash.finish() != slot.hash.finish()) {
            differing.fetch_or(u32{1} << index, std::memory_order_relaxed);
        }
    };
    auto const threads_again =
        app::parallel_for(m_vma, blocks.size() * (m_request.rounds - 1), m_request.threads, again);
    m_tally.threads = std::max({m_tally.threads, threads, threads_again});

    for (auto index = usize{0}; index < blocks.size(); ++index) {
        if ((differing.load(std::memory_order_relaxed) & (u32{1} << index)) == 0) {
            continue;
        }
        auto &slot = *blocks[index];
        slot.progress = Slot::Progress::LeftOut;
        slot.file = ustl::NONE;
        m_tally.has_failed = true;
        auto _ =
            ort::debug_line({"sha256sum: ", slot.path.view(), ": its rounds gave different sums"});
    }
}

auto Sums::leave_out(std::string_view const path, Status const status) -> void {
    m_tally.has_failed = true;
    auto _ = ort::debug_line({"sha256sum: reading ", path, " failed: ", ours::to_string(status)});
}
} // namespace sha256sum
