/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "guest_checks.hpp"

#include <ours/vdso.hpp>
#include <ours/vmo.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <utility>

#include <app/file.hpp>
#include <app/mapped_buffer.hpp>
#include <app/parallel.hpp>
#include <app/path.hpp>
#include <app/text.hpp>
#include <app/tree_walk.hpp>
#include <fsio/fsio.hpp>
#include <ort/debug.hpp>
#include <ort/spin_hint.hpp>
#include <ustl/lazy_init.hpp>
#include <ustl/mem/align.hpp>

namespace app::tests {
namespace {
    using ours::Status;
    using ours::Uandle;
    using prot::io::DirentType;
    using prot::io::Flags;

    // Larger than the stack.
    constinit ustl::LazyInit<TreeWalk> WALK;

    class Checks final {
      public:
        auto expect(std::string_view const what, bool const holds) -> void {
            if (!holds) {
                m_ok = false;
                auto _ = ort::debug_line({"app: ", what, " FAILED"});
            }
        }

        [[nodiscard]]
        auto ok() const -> bool {
            return m_ok;
        }

      private:
        bool m_ok = true;
    };

    /// Whether this process can write at |address|, asked of the kernel, which answers InvArgs where
    /// a store would end the program.
    auto is_writable(Uandle const vmo, usize const address) -> bool {
        return ours::vmo_get_size(vmo, reinterpret_cast<u64 *>(address)) == Status::Ok;
    }

    auto check_memory(Checks &checks, Uandle const vma, Uandle const vmo) -> void {
        constexpr auto SIZE = usize{1} << 20;
        checks.expect("a buffer of no bytes is refused", MappedBuffer::create(vma, 0).is_err());
        auto made = MappedBuffer::create(vma, SIZE - 1);
        checks.expect("a buffer is made", made.is_ok());
        if (made.is_err()) {
            return;
        }
        auto first = std::move(made).unwrap();
        checks.expect("a buffer is whole pages", first.bytes().size() == SIZE);
        checks.expect("a buffer is zeroed",
                      std::ranges::all_of(first.bytes(), [](u8 const byte) { return byte == 0; }));
        first.bytes().back() = 7;
        auto const last = reinterpret_cast<usize>(&first.bytes().back() + 1) - sizeof(u64);
        {
            auto const second = std::move(first);
            checks.expect("a moved buffer keeps its bytes", second.bytes().back() == 7);
            // NOLINTNEXTLINE(bugprone-use-after-move): bytes() says what is left after a move.
            checks.expect("a buffer moved from has none", first.bytes().empty());
            checks.expect("a buffer can be written to its end", is_writable(vmo, last));
        }
        checks.expect("a buffer gives its memory back", !is_writable(vmo, last));
    }

    auto check_threads(Checks &checks, Uandle const vma, Uandle const vmo) -> void {
        constexpr auto WORKERS = usize{4};

        // Each task waits for all the others to have begun, so they end only if they do run at once.
        auto begun = std::atomic<usize>{0};
        auto workers_seen = std::atomic<u32>{0};
        auto const together = parallel_for(vma, WORKERS, WORKERS, [&](usize, usize const worker) {
            workers_seen.fetch_or(u32{1} << worker);
            begun.fetch_add(1);
            while (begun.load() != WORKERS) {
                ort::spin_hint();
            }
        });
        checks.expect("four threads run at once", together == WORKERS);
        checks.expect("each has a number of its own", workers_seen.load() == 0b1111);

        // Below a thread's stack is a page that cannot be written. The caller's own stack is not
        // parallel_for()'s, so only the other thread looks; both tasks wait
        // for each other, so that it has one.
        auto stack_ends = false;
        begun = 0;
        parallel_for(vma, 2, 2, [&](usize, usize const worker) {
            constexpr auto STACK_SIZE = usize{64} << 10;
            begun.fetch_add(1);
            while (begun.load() != 2) {
                ort::spin_hint();
            }
            if (worker == 1) {
                auto const local = u64{0};
                auto const top = ustl::round_up(reinterpret_cast<usize>(&local), usize{4096});
                auto const bottom = top - STACK_SIZE;
                stack_ends = is_writable(vmo, bottom) && !is_writable(vmo, bottom - sizeof(u64));
            }
        });
        checks.expect("a page guards the end of a thread's stack", stack_ends);

        // Many rounds, so that a task that is lost or done twice only now and then shows.
        auto done = std::array<std::atomic<u8>, 100>{};
        for (auto round = 0; round < 200; ++round) {
            auto const count = [&](usize const task, usize) { done[task].fetch_add(1); };
            if (parallel_for(vma, done.size(), WORKERS, count) != WORKERS) {
                checks.expect("a finished round leaves room for the next", false);
                return;
            }
        }
        checks.expect("each task is done once a round",
                      std::ranges::all_of(done, [](auto &times) { return times.load() == 200; }));

        auto calls = std::atomic<usize>{0};
        auto const count = [&](usize, usize) { calls.fetch_add(1); };
        checks.expect("no tasks need no thread", parallel_for(vma, 0, WORKERS, count) == 1);
        checks.expect("no tasks make no call", calls.load() == 0);
        checks.expect("there are never more threads than tasks",
                      parallel_for(vma, 2, WORKERS, count) == 2);
        checks.expect("nor more than the most", parallel_for(vma, 100, 100, count) == MAX_WORKERS);
        checks.expect("without room for a stack the caller does it all",
                      parallel_for(Uandle::Invalid, 100, WORKERS, count) == 1);
        checks.expect("and leaves nothing out", calls.load() == 202);
    }

    /// Opens what |path| names, which a caller closes with fsio::close(), or says it could not.
    auto open(Checks &checks, Path const &path, Flags const flags) -> Uandle {
        auto const opened = fsio::open(path.view(), flags);
        checks.expect(path.view(), opened.is_ok());
        if (opened.is_err()) {
            return Uandle::Invalid;
        }
        return opened.unwrap();
    }

    auto check_files(Checks &checks, Uandle const vma) -> void {
        constexpr auto SIZE = usize{300'000};
        constexpr auto NUM_FILES = usize{80};
        // With such names the entries of 80 files take two replies.
        constexpr auto PREFIX = std::string_view{
            "a-name-long-enough-for-the-listing-of-its-directory-to-need-another-reply-"};
        constexpr auto MAKE_DIRECTORY = Flags::ProtocolDirectory | Flags::FlagMustCreate;

        auto const root = Path::parse("/vfs/tmp/walk").unwrap();
        auto inner = root;
        checks.expect("a path goes down", inner.push("inner") == Status::Ok);
        for (auto const &path: {root, inner}) {
            checks.expect("a directory is made",
                          fsio::close(open(checks, path, MAKE_DIRECTORY)) == Status::Ok);
        }
        auto const file_at = [&](usize const index) {
            auto path = inner;
            checks.expect("a path goes down", path.push(PREFIX) == Status::Ok);
            path.pop();
            auto name = Text<PREFIX.size() + 20>{};
            name.append(PREFIX);
            name.append(format_u64(index).view());
            checks.expect("a path goes down", path.push(name.view()) == Status::Ok);
            return path;
        };
        for (auto index = usize{0}; index < NUM_FILES; ++index) {
            auto const file =
                open(checks, file_at(index), Flags::PermWriteBytes | Flags::FlagMustCreate);
            checks.expect("a file is made", fsio::close(file) == Status::Ok);
        }

        auto const data = MappedBuffer::create(vma, SIZE);
        auto const back = MappedBuffer::create(vma, SIZE);
        if (data.is_ok() && back.is_ok()) {
            auto const written = data->bytes().first(SIZE);
            for (auto index = usize{0}; index < SIZE; ++index) {
                written[index] = static_cast<u8>(index * 31 + (index >> 12));
            }
            auto const out = open(checks, file_at(0), Flags::PermWriteBytes);
            checks.expect("a file is written whole", write_all(out, written) == Status::Ok);
            auto const in = open(checks, file_at(0), Flags::PermReadBytes);
            auto const read = read_all(in, back->bytes());
            checks.expect("a file is read whole", read.is_ok() && *read == SIZE);
            checks.expect("and holds what was written",
                          std::ranges::equal(written, back->bytes().first(SIZE)));
            auto _ = fsio::close(in);
            auto _ = fsio::close(out);
        }

        auto directories = usize{0};
        auto files = usize{0};
        WALK->start(root);
        for (auto next = WALK->next(); next.is_err() || next->is_some(); next = WALK->next()) {
            if (next.is_err()) {
                checks.expect(next.unwrap_err().path, false);
            } else if ((*next)->type == DirentType::Directory) {
                directories += 1;
                checks.expect("the directory is the one made", (*next)->relative == "inner");
            } else {
                files += 1;
            }
        }
        checks.expect("a walk gives every directory", directories == 1);
        checks.expect("a walk gives every file", files == NUM_FILES);

        for (auto index = usize{0}; index < NUM_FILES; ++index) {
            checks.expect("a file is removed", fsio::unlink(file_at(index).view()) == Status::Ok);
        }
        for (auto const &path: {inner, root}) {
            checks.expect("a directory is removed", fsio::unlink(path.view()) == Status::Ok);
        }

        // Another server's tree, and one that has this program in it.
        auto found = false;
        WALK->start(Path::parse("/boot").unwrap());
        for (auto next = WALK->next(); next.is_err() || next->is_some(); next = WALK->next()) {
            if (next.is_err()) {
                checks.expect(next.unwrap_err().path, false);
            } else {
                found = found || (*next)->relative == "bin/shell";
            }
        }
        checks.expect("a walk of /boot finds bin/shell", found);

        // Where nothing is, the walk says so once and ends.
        WALK->start(Path::parse("/vfs/tmp/walk").unwrap());
        auto const missing = WALK->next();
        checks.expect("a walk of nothing fails",
                      missing.is_err() && missing.unwrap_err().status == Status::NotFound);
        auto const end = WALK->next();
        checks.expect("and ends", end.is_ok() && end->is_none());
    }
} // namespace

auto check_library(Uandle const vma, bool const has_namespace) -> void {
    auto checks = Checks{};
    auto vmo = Uandle::Invalid;
    checks.expect("a VMO is made",
                  ours::vmo_create(4096, ours::VmoOptions::None, &vmo) == Status::Ok);
    check_memory(checks, vma, vmo);
    check_threads(checks, vma, vmo);
    auto _ = ours::uandle_close(vmo);
    if (has_namespace) {
        auto _ = WALK.init();
        check_files(checks, vma);
    }
    if (checks.ok()) {
        auto _ = ort::debug_line("app: library checks passed");
    } else {
        auto _ = ort::debug_line("app: library checks FAILED");
    }
}
} // namespace app::tests
