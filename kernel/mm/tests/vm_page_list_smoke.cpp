/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// Host unit test for VmPageOrMarker, VmPageList, and VmPageSpliceList: verifies
/// move-only VmPageOrMarker semantics, 16-entry chunking across aligned and
/// unaligned boundaries, range walks and pruning, atomic take_range_from(), and
/// the VmPageSpliceList state machine including automatic cleanup of unpopped
/// pages on destruction.
#include <ours/mm/vm_page_list.hpp>
#include <ours/mm/vm_page_splice_list.hpp>

#include <memory>
#include <string_view>
#include <vector>

#include <cstdio>
#include <cstdlib>

#include "smoke_checks.hpp"

namespace {
std::vector<ours::mm::PmFrame *> FREED_FRAMES;
} // namespace

namespace ours {
template <typename String, typename FormatArgs>
[[noreturn]]
auto vpanic(String, FormatArgs const &) -> void {
    std::fprintf(stderr, "PANIC\n");
    std::abort();
}

[[noreturn]]
auto vpanic(std::string_view message) -> void {
    std::fprintf(stderr, "PANIC: %.*s\n", static_cast<int>(message.size()), message.data());
    std::abort();
}

namespace mm {
    VmPageSpliceList::~VmPageSpliceList() {
        drain_remaining([](VmPage *const frame) { FREED_FRAMES.push_back(frame); });
    }
} // namespace mm
} // namespace ours

namespace {
using ours::PgOff;
using ours::Status;
using ours::mm::PageFrame;
using ours::mm::PmFrame;
using ours::mm::VmPageList;
using ours::mm::VmPageOrMarker;
using ours::mm::VmPageSpliceList;
using ours::mm::ZoneType;
using ours::mm::test::SmokeChecks;

/// Deterministic failing MemoryResource for host OOM and zero-alloc tests.
class CountingResource final: public ustl::collections::MemoryResource {
  public:
    usize total_allocs = 0;
    usize live_allocs = 0;
    usize fail_on_alloc = ~usize{0};

    auto reset(usize const fail_at = ~usize{0}) -> void {
        total_allocs = 0;
        fail_on_alloc = fail_at;
    }

  protected:
    auto do_try_allocate(std::size_t const bytes, std::size_t const alignment) noexcept
        -> ustl::Result<void *, ustl::collections::Error> override {
        auto const n = total_allocs;
        total_allocs += 1;
        if (n >= fail_on_alloc) {
            return ustl::err(ustl::collections::Error::OutOfMemory);
        }
        auto res = ustl::collections::new_delete_resource()->try_allocate(bytes, alignment);
        if (res.is_ok()) {
            live_allocs += 1;
        }
        return res;
    }

    auto do_deallocate(void *const pointer, std::size_t const bytes,
                       std::size_t const alignment) noexcept -> void override {
        live_allocs -= 1;
        ustl::collections::new_delete_resource()->deallocate(pointer, bytes, alignment);
    }
};

auto make_frames(usize const n) -> std::unique_ptr<PmFrame[]> {
    auto frames = std::make_unique<PmFrame[]>(n);
    for (usize i = 0; i < n; ++i) {
        frames[i].init(ZoneType::Normal, 0, 0);
    }
    return frames;
}

auto test_slot_move_semantics(SmokeChecks &checks) -> void {
    auto frames = make_frames(2);

    auto s0 = VmPageOrMarker::page(&frames[0]);
    checks.check(s0.is_page() && s0.page() == &frames[0] && !s0.is_empty() && !s0.is_zero_marker(),
                 "Slot::page holds the frame pointer");

    auto s1 = ustl::move(s0);
    // NOLINTNEXTLINE(bugprone-use-after-move): intentionally verifying moved-from Slot is emptied.
    checks.check(s0.is_empty() && s1.is_page() && s1.page() == &frames[0],
                 "move transfers ownership and empties source Slot");

    auto prev = s1.swap(VmPageOrMarker::zero_marker());
    checks.check(s1.is_zero_marker() && prev.is_page() && prev.release_page() == &frames[0] &&
                     prev.is_empty(),
                 "swap exchanges content atomically and release_page empties Slot");

    s1.clear_zero_marker();
    checks.check(s1.is_empty(), "clear_zero_marker empties a marker Slot");
}

auto test_insert_lookup_replace_remove(SmokeChecks &checks) -> void {
    auto frames = make_frames(4);
    VmPageList list;

    checks.check(list.is_empty() && list.num_pages() == 0 && list.lookup(0) == nullptr,
                 "fresh VmPageList is empty");

    // Span multiple 16-slot chunks: 0, 15, 16, 47.
    auto ok = list.insert_page(0, &frames[0]) == Status::Ok &&
              list.insert_zero_marker(15) == Status::Ok &&
              list.insert_page(16, &frames[1]) == Status::Ok &&
              list.insert_page(47, &frames[2]) == Status::Ok;
    checks.check(ok && !list.is_empty() && list.num_pages() == 3,
                 "insertions across chunk boundaries update num_pages accurately");

    // Refuses overwrite without consuming the caller's Slot.
    auto dup = VmPageOrMarker::page(&frames[3]);
    auto const dup_status = list.insert(0, dup);
    checks.check(dup_status == Status::AlreadyExists && dup.is_page() &&
                     dup.release_page() == &frames[3],
                 "AlreadyExists leaves caller Slot untouched and still owning its page");

    checks.check(list.lookup(0) != nullptr && list.lookup(0)->page() == &frames[0] &&
                     list.lookup(1) == nullptr && list.lookup(15) != nullptr &&
                     list.lookup(15)->is_zero_marker() && list.lookup(16)->page() == &frames[1] &&
                     list.lookup(47)->page() == &frames[2],
                 "lookup returns nullptr for empty slots and Slot const* for occupied slots");

    // In-place replacements keep chunk intact and update num_pages.
    list.replace_zero_marker(15, &frames[3]);
    checks.check(list.num_pages() == 4 && list.lookup(15)->page() == &frames[3],
                 "replace_zero_marker installs page and increments num_pages");
    auto *const replaced = list.replace_page_with_zero_marker(16);
    checks.check(replaced == &frames[1] && list.num_pages() == 3 &&
                     list.lookup(16)->is_zero_marker(),
                 "replace_page_with_zero_marker returns page and decrements num_pages");

    // remove_page ignores zero markers; remove_zero_marker ignores pages.
    checks.check(list.remove_page(16) == nullptr && !list.remove_zero_marker(0),
                 "typed removes leave mismatched slot kinds untouched");
    checks.check(list.remove_zero_marker(16) && list.lookup(16) == nullptr,
                 "remove_zero_marker clears marker and prunes empty chunk");
    checks.check(list.remove_page(0) == &frames[0] && list.remove_page(15) == &frames[3] &&
                     list.remove_page(47) == &frames[2] && list.is_empty() && list.num_pages() == 0,
                 "removing every slot leaves VmPageList empty with zero chunks");
}

auto test_range_walks_and_pruning(SmokeChecks &checks) -> void {
    auto frames = make_frames(10);
    VmPageList list;

    // Populate slots across chunks 0, 1, 2, 5.
    PgOff const page_indices[] = {2, 15, 16, 17, 31, 32, 80};
    for (usize i = 0; i < 7; ++i) {
        auto _ = list.insert_page(page_indices[i], &frames[i]);
    }
    auto _ = list.insert_zero_marker(10);
    _ = list.insert_zero_marker(33);

    checks.check(list.has_content_in(10, 11) && !list.has_content_in(11, 15) &&
                     !list.has_content_in(34, 80) && list.has_content_in(80, 81),
                 "has_content_in handles unaligned bounds and empty gaps");
    checks.check(list.num_pages_in(0, 100) == 7 && list.num_pages_in(15, 33) == 5 &&
                     list.num_pages_in(10, 11) == 0,
                 "num_pages_in counts only real pages inside [first, last)");

    // Early stop in for_each_in_range.
    std::vector<PgOff> visited;
    list.for_each_in_range(10, 81, [&](PgOff const idx, VmPageOrMarker const &) {
        visited.push_back(idx);
        if (idx == 17) {
            return VmPageList::VisitAction::Stop;
        }
        return VmPageList::VisitAction::Continue;
    });
    checks.check(visited.size() == 4 && visited[0] == 10 && visited[1] == 15 && visited[2] == 16 &&
                     visited[3] == 17,
                 "for_each_in_range visits ascending indices and honors VisitAction::Stop");

    // Mutating remove_in_range over [15, 34) with early stop preserves invariants.
    usize removed_pages = 0;
    list.remove_in_range(15, 34, [&](PgOff const idx, VmPageOrMarker &slot) {
        if (idx == 32) {
            return VmPageList::VisitAction::Stop;
        }
        if (slot.is_page()) {
            auto _ = slot.release_page();
            removed_pages += 1;
        }
        return VmPageList::VisitAction::Continue;
    });
    // Chunk 1 (indices 16..31) was completely emptied and pruned; 15 was removed from chunk 0.
    checks.check(removed_pages == 4 && list.num_pages() == 3 && list.lookup(15) == nullptr &&
                     list.lookup(16) == nullptr && list.lookup(31) == nullptr &&
                     list.lookup(32) != nullptr && list.lookup(33) != nullptr,
                 "remove_in_range updates num_pages, prunes emptied chunks, and stops cleanly");

    // take_all_from + drain.
    VmPageList other;
    other.take_all_from(list);
    checks.check(list.is_empty() && list.num_pages() == 0 && other.num_pages() == 3,
                 "take_all_from transfers chunks in O(1)");
    usize drained = 0;
    other.drain([&drained](PmFrame *) { drained += 1; });
    checks.check(drained == 3 && other.is_empty() && other.num_pages() == 0,
                 "drain releases every page and empties the list");
}

auto test_splice_list_lifecycle_and_unaligned_transfer(SmokeChecks &checks) -> void {
    auto frames = make_frames(8);
    VmPageList src;

    // Put content across chunk boundaries around unaligned range [13, 37) (24 pages).
    auto _ = src.insert_page(12, &frames[0]); // before range
    _ = src.insert_page(13, &frames[1]);      // dst 0
    _ = src.insert_zero_marker(15);           // dst 2 (kept in src to simulate hiding)
    _ = src.insert_page(16, &frames[2]);      // dst 3 (replaced with marker in src)
    _ = src.insert_page(31, &frames[3]);      // dst 18 (crosses dst chunk 0 -> 1!)
    _ = src.insert_zero_marker(36);           // dst 23 (cleared from src)
    _ = src.insert_page(37, &frames[4]);      // after range

    VmPageSpliceList splice(24);
    checks.check(splice.is_initialized() && splice.is_empty() && splice.num_pages() == 24,
                 "fresh VmPageSpliceList starts Initialized and empty");

    auto const status =
        splice.take_from(src, 13, [](PgOff const idx, VmPageOrMarker &slot) -> VmPageOrMarker {
            if (slot.is_zero_marker()) {
                if (idx == 36) {
                    slot.clear_zero_marker();
                }
                return VmPageOrMarker::zero_marker();
            }
            auto *const page = slot.release_page();
            if (idx == 16) {
                slot = VmPageOrMarker::zero_marker();
            }
            return VmPageOrMarker::page(page);
        });
    checks.check(
        status == Status::Ok && splice.is_finalized() && !splice.is_empty() &&
            src.num_pages() == 2 && src.lookup(12)->page() == &frames[0] &&
            src.lookup(13) == nullptr && src.lookup(15)->is_zero_marker() &&
            src.lookup(16)->is_zero_marker() && src.lookup(31) == nullptr &&
            src.lookup(36) == nullptr && src.lookup(37)->page() == &frames[4],
        "unaligned take_from transfers across chunk boundaries and preserves outside slots");

    bool pop_ok = true;
    for (usize i = 0; i < 24; ++i) {
        auto slot = splice.pop();
        if (i == 0) {
            pop_ok = pop_ok && slot.is_page() && slot.release_page() == &frames[1];
        } else if (i == 2 || i == 23) {
            pop_ok = pop_ok && slot.is_zero_marker();
            slot.clear_zero_marker();
        } else if (i == 3) {
            pop_ok = pop_ok && slot.is_page() && slot.release_page() == &frames[2];
        } else if (i == 18) {
            pop_ok = pop_ok && slot.is_page() && slot.release_page() == &frames[3];
        } else {
            pop_ok = pop_ok && slot.is_empty();
        }
    }
    checks.check(pop_ok && splice.is_processed() && splice.is_empty() && splice.position() == 24,
                 "pop yields exact pages, markers, and gaps in order and ends Processed");

    // All-gap splice list transitions Initialized -> Finalized -> Processed cleanly.
    VmPageSpliceList all_gaps(40);
    auto const gap_status = all_gaps.take_from(
        src, 100, [](PgOff, VmPageOrMarker &) { return VmPageOrMarker::empty(); });
    checks.check(gap_status == Status::Ok && all_gaps.is_finalized() && all_gaps.is_empty(),
                 "all-gap take_from still finalizes the splice list");
    bool gaps_ok = true;
    for (usize i = 0; i < 40; ++i) {
        gaps_ok = gaps_ok && all_gaps.pop().is_empty();
    }
    checks.check(gaps_ok && all_gaps.is_processed(),
                 "all-gap splice list pops empty slots cleanly");

    // Destructor frees every unpopped page across inline and overflow chunks,
    // and never double-frees popped pages.
    FREED_FRAMES.clear();
    {
        VmPageSpliceList partial(100);
        auto s0 = VmPageOrMarker::page(&frames[5]);
        auto s1 = VmPageOrMarker::page(&frames[6]);
        auto s2 = VmPageOrMarker::page(&frames[7]);
        auto const ins = partial.append(0, s0) == Status::Ok &&
                         partial.append(5, s1) == Status::Ok &&
                         partial.append(80, s2) == Status::Ok;
        partial.finalize();
        auto first = partial.pop();
        checks.check(ins && first.is_page() && first.release_page() == &frames[5],
                     "manual append + finalize + pop hands out first page");
    }
    checks.check(FREED_FRAMES.size() == 2 && FREED_FRAMES[0] == &frames[6] &&
                     FREED_FRAMES[1] == &frames[7],
                 "~VmPageSpliceList frees remaining unpopped pages across inline and heap chunks");

    // Multi-chunk dense + sparse transfer spanning 3 chunks (> 2 * CHUNK_CAPACITY).
    {
        constexpr usize N = 75;
        auto dense_frames = make_frames(N);
        VmPageList wide_src;
        for (usize i = 0; i < N; ++i) {
            if (i % 3 == 0) {
                auto _ = wide_src.insert_page(static_cast<PgOff>(i + 7), &dense_frames[i]);
            } else if (i == 40) {
                auto _ = wide_src.insert_zero_marker(static_cast<PgOff>(i + 7));
            }
        }
        VmPageSpliceList wide_splice(N);
        auto const wide_st =
            wide_splice.take_from(wide_src, 7, [](PgOff, VmPageOrMarker &entry) -> VmPageOrMarker {
                if (entry.is_zero_marker()) {
                    entry.clear_zero_marker();
                    return VmPageOrMarker::zero_marker();
                }
                return VmPageOrMarker::page(entry.release_page());
            });
        bool wide_ok = wide_st == Status::Ok && wide_splice.is_finalized() && wide_src.is_empty();
        for (usize i = 0; i < N; ++i) {
            auto got = wide_splice.pop();
            if (i % 3 == 0) {
                wide_ok = wide_ok && got.is_page() && got.release_page() == &dense_frames[i];
            } else if (i == 40) {
                wide_ok = wide_ok && got.is_zero_marker();
                got.clear_zero_marker();
            } else {
                wide_ok = wide_ok && got.is_empty();
            }
        }
        checks.check(wide_ok && wide_splice.is_processed() && wide_splice.is_empty(),
                     "multi-chunk overflow take_from + pop preserves every page, marker, and gap");
    }

    // Unfinalized splice list abandoned before finalize() still frees all appended pages.
    FREED_FRAMES.clear();
    {
        VmPageSpliceList abandoned(100);
        auto a0 = VmPageOrMarker::page(&frames[5]);
        auto a1 = VmPageOrMarker::page(&frames[6]);
        auto _ = abandoned.append(2, a0);
        _ = abandoned.append(70, a1);
    }
    checks.check(FREED_FRAMES.size() == 2 && FREED_FRAMES[0] == &frames[5] &&
                     FREED_FRAMES[1] == &frames[6],
                 "~VmPageSpliceList frees unfinalized inline and overflow pages on early exit");

    src.drain([](PmFrame *) {});
}

auto test_extensibility_oom_and_consume(SmokeChecks &checks) -> void {
    auto frames = make_frames(VmPageSpliceList::CHUNK_CAPACITY + 10);
    CountingResource res;

    // VmPageList deterministic OOM on chunk alloc (#0) and B-tree alloc (#1).
    {
        VmPageList list(res);
        res.reset(0);
        auto const st0 = list.insert_page(0, &frames[0]);
        checks.check(st0 == Status::OutOfMem && list.is_empty() && res.live_allocs == 0,
                     "VmPageList handles chunk-allocation OOM with zero leaks");

        res.reset(1);
        auto const st1 = list.insert_page(0, &frames[0]);
        checks.check(st1 == Status::OutOfMem && list.is_empty() && res.live_allocs == 0,
                     "VmPageList rolls back Node on B-tree OOM with zero leaks");

        res.reset();
        auto const st2 = list.insert_page(0, &frames[0]) == Status::Ok &&
                         list.insert_page(VmPageList::PAGE_FAN_OUT + 1, &frames[1]) == Status::Ok;
        checks.check(st2 && list.num_pages() == 2 &&
                         list.lookup(VmPageList::PAGE_FAN_OUT + 1)->page() == &frames[1],
                     "VmPageList with injected MemoryResource inserts across chunks");
        list.drain([](PmFrame *) {});
    }
    checks.check(res.live_allocs == 0, "VmPageList frees all allocations on drain");

    // Inline transfer (<= CHUNK_CAPACITY) performs ZERO heap allocations even unaligned.
    {
        VmPageList src;
        for (usize i = 0; i < VmPageSpliceList::CHUNK_CAPACITY; ++i) {
            auto _ = src.insert_page(static_cast<PgOff>(i + 13), &frames[i]);
        }
        res.reset(0);
        VmPageSpliceList splice(VmPageSpliceList::CHUNK_CAPACITY, res);
        auto const st = splice.take_from(src, 13, [](PgOff, VmPageOrMarker &e) {
            return VmPageOrMarker::page(e.release_page());
        });
        checks.check(st == Status::Ok && res.total_allocs == 0 && src.is_empty(),
                     "unaligned full-inline take_from performs zero heap allocations");
        for (usize i = 0; i < VmPageSpliceList::CHUNK_CAPACITY; ++i) {
            auto _ = splice.pop().release_page();
        }
    }

    // Overflow OOM on VmPageSpliceList preserves source & leaks zero chunks.
    {
        constexpr usize CAP = VmPageSpliceList::CHUNK_CAPACITY;
        VmPageList src;
        auto _ = src.insert_page(0, &frames[0]);
        _ = src.insert_page(static_cast<PgOff>(CAP), &frames[1]);
        _ = src.insert_page(static_cast<PgOff>(2 * CAP), &frames[2]);

        res.reset(1); // Allow 1st overflow chunk, fail 2nd overflow chunk.
        VmPageSpliceList splice(2 * CAP + 1, res);
        auto const st = splice.take_from(src, 0, [](PgOff, VmPageOrMarker &e) {
            return VmPageOrMarker::page(e.release_page());
        });
        checks.check(st == Status::OutOfMem && splice.is_initialized() && splice.is_empty() &&
                         src.num_pages() == 3 && res.live_allocs == 0,
                     "overflow OOM frees pre-allocated pool and preserves source untouched");
        src.drain([](PmFrame *) {});
    }

    // mutate_entries() + consume(on_entry, on_gap) with maximal coalesced gaps and early stop.
    {
        VmPageSpliceList splice(100);
        auto e0 = VmPageOrMarker::page(&frames[0]);
        auto e1 = VmPageOrMarker::zero_marker();
        auto e2 = VmPageOrMarker::page(&frames[1]);
        auto const ok = splice.append(3, e0) == Status::Ok && splice.append(7, e1) == Status::Ok &&
                        splice.append(80, e2) == Status::Ok;
        splice.finalize();

        // Mutate entry 7 from ZeroMarker to Page(&frames[2]) in place.
        auto const mut_st = splice.mutate_entries([&](usize const idx, VmPageOrMarker &entry) {
            if (idx == 7) {
                entry.clear_zero_marker();
                entry = VmPageOrMarker::page(&frames[2]);
            }
            return Status::Ok;
        });

        std::vector<std::pair<usize, usize>> gaps;
        std::vector<std::pair<usize, PmFrame *>> entries;
        // Stop on the gap [8, 80), then resume consume() to finish.
        auto const first_pass = splice.consume(
            [&](usize const idx, VmPageOrMarker &&entry) {
                entries.push_back({idx, entry.release_page()});
                return Status::Ok;
            },
            [&](usize const start, usize const end) {
                if (start == 8) {
                    return Status::ShouldWait;
                }
                gaps.push_back({start, end});
                return Status::Ok;
            });
        auto const paused_at = splice.position();
        auto const second_pass = splice.consume(
            [&](usize const idx, VmPageOrMarker &&entry) {
                entries.push_back({idx, entry.release_page()});
                return Status::Ok;
            },
            [&](usize const start, usize const end) {
                gaps.push_back({start, end});
                return Status::Ok;
            });

        checks.check(ok && mut_st == Status::Ok && first_pass == Status::ShouldWait &&
                         paused_at == 8 && second_pass == Status::Ok && splice.is_processed() &&
                         entries.size() == 3 && entries[0].first == 3 &&
                         entries[0].second == &frames[0] && entries[1].first == 7 &&
                         entries[1].second == &frames[2] && entries[2].first == 80 &&
                         entries[2].second == &frames[1] && gaps.size() == 4 &&
                         gaps[0] == std::pair<usize, usize>{0, 3} &&
                         gaps[1] == std::pair<usize, usize>{4, 7} &&
                         gaps[2] == std::pair<usize, usize>{8, 80} &&
                         gaps[3] == std::pair<usize, usize>{81, 100},
                     "mutate_entries and resumable consume report exact entries and maximal gaps");
    }
}

auto test_sparse_zero_intervals(SmokeChecks &checks) -> void {
    auto frames = make_frames(8);

    // 1. Sparse 4096-page zero interval uses constant chunks and answers
    // lookup(), is_zero(), has_content_in(), and AlreadyExists accurately.
    {
        CountingResource res;
        VmPageList list(res);
        checks.check(list.insert_zero_range(10, 4106) == Status::Ok &&
                         list.num_zero_intervals() == 1 && list.num_pages() == 0 &&
                         res.live_allocs <= 4,
                     "4096-page insert_zero_range stores only two endpoints in O(1) chunks");
        checks.check(!list.is_zero(9) && list.lookup(9) == nullptr && list.is_zero(10) &&
                         list.is_zero(1000) && list.is_zero(4105) && !list.is_zero(4106) &&
                         list.lookup(4106) == nullptr,
                     "lookup and is_zero resolve endpoints, interior, and outside accurately");
        checks.check(list.has_content_in(500, 600) && list.has_content_in(0, 11) &&
                         !list.has_content_in(0, 10) && !list.has_content_in(4106, 5000),
                     "has_content_in detects strictly-interior and straddling zero intervals");
        checks.check(list.insert_page(500, &frames[0]) == Status::AlreadyExists &&
                         list.insert_zero_marker(500) == Status::AlreadyExists &&
                         list.insert_zero_range(500, 510) == Status::AlreadyExists,
                     "insertions overlapping a zero interval are rejected with AlreadyExists");
        list.drain([](PmFrame *) {});
        checks.check(list.is_empty() && list.num_zero_intervals() == 0 && res.live_allocs == 0,
                     "drain clears zero intervals and frees all chunks");
    }

    // 2. Coalescing with adjacent ZeroMarkers and ZeroIntervals.
    {
        VmPageList list;
        auto ok = list.insert_zero_marker(10) == Status::Ok &&
                  list.insert_zero_range(11, 20) == Status::Ok && list.num_zero_intervals() == 1 &&
                  list.insert_zero_marker(20) == Status::Ok &&
                  list.insert_zero_range(21, 30) == Status::Ok && list.num_zero_intervals() == 1;
        // Separate interval [40, 50), then bridge [30, 40) merges 2 -> 1.
        ok = ok && list.insert_zero_range(40, 50) == Status::Ok && list.num_zero_intervals() == 2 &&
             list.insert_zero_range(30, 40) == Status::Ok && list.num_zero_intervals() == 1;
        bool all_zero = true;
        for (PgOff idx = 10; idx < 50; ++idx) {
            if (!list.is_zero(idx)) {
                all_zero = false;
            }
        }
        checks.check(ok && all_zero && !list.is_zero(9) && !list.is_zero(50),
                     "insert_zero_range coalesces adjacent markers and merges bridged intervals");
        list.drain([](PmFrame *) {});
    }

    // 3. replace_zero_with_page() splits across start, end, middle, and
    // collapses 1-page remainders back to ZeroMarker.
    {
        VmPageList list;
        auto ok = list.insert_zero_range(10, 13) == Status::Ok && // [10, 12]
                  list.replace_zero_with_page(11, &frames[0]) == Status::Ok &&
                  list.num_zero_intervals() == 0 && list.num_pages() == 1 &&
                  list.lookup(10)->is_zero_marker() && list.lookup(11)->page() == &frames[0] &&
                  list.lookup(12)->is_zero_marker();
        checks.check(ok, "splitting a 3-page interval at its center yields two ZeroMarkers");

        ok = list.insert_zero_range(30, 80) == Status::Ok && // [30, 79]
             list.replace_zero_with_page(30, &frames[1]) == Status::Ok &&
             list.num_zero_intervals() == 1 &&
             list.replace_zero_with_page(79, &frames[2]) == Status::Ok &&
             list.num_zero_intervals() == 1 &&
             list.replace_zero_with_page(50, &frames[3]) == Status::Ok &&
             list.num_zero_intervals() == 2 &&
             list.replace_zero_with_page(32, &frames[4]) == Status::Ok &&
             list.num_zero_intervals() == 2 && list.lookup(31)->is_zero_marker();
        checks.check(
            ok && list.num_pages() == 5 && list.is_zero(33) && list.is_zero(49) &&
                list.lookup(50)->page() == &frames[3] && list.is_zero(51) && list.is_zero(78) &&
                list.lookup(79)->page() == &frames[2],
            "replace_zero_with_page splits start, end, interior, and 1-page tails cleanly");
        list.drain([](PmFrame *) {});
    }

    // 4. clear_zero_range() splits, clips tails, and leaves real pages intact.
    {
        VmPageList list;
        auto ok = list.insert_zero_range(0, 100) == Status::Ok &&
                  list.replace_zero_with_page(50, &frames[0]) == Status::Ok &&
                  list.clear_zero_range(20, 80) == Status::Ok;
        checks.check(ok && list.num_pages() == 1 && list.lookup(50)->page() == &frames[0] &&
                         list.num_zero_intervals() == 2 && list.is_zero(0) && list.is_zero(19) &&
                         !list.is_zero(20) && !list.is_zero(49) && !list.is_zero(51) &&
                         !list.is_zero(79) && list.is_zero(80) && list.is_zero(99),
                     "clear_zero_range clips intervals around real pages without touching pages");

        // Punch a hole inside [80, 99] leaving a 1-page left tail at 80 and
        // a 1-page right tail at 99.
        ok = list.clear_zero_range(81, 99) == Status::Ok;
        checks.check(ok && list.num_zero_intervals() == 1 && list.lookup(80)->is_zero_marker() &&
                         !list.is_zero(81) && !list.is_zero(98) &&
                         list.lookup(99)->is_zero_marker(),
                     "clear_zero_range inside one interval collapses 1-page tails to ZeroMarkers");
        list.drain([](PmFrame *) {});
    }

    // 5. Deterministic OOM rollback for insert_zero_range, replace_zero_with_page,
    // and clear_zero_range leaves VmPageList and live_allocs completely intact.
    {
        CountingResource res;
        VmPageList list(res);

        // Fail on the second chunk allocation of insert_zero_range(0, 100).
        res.reset(2);
        auto const oom_ins = list.insert_zero_range(0, 100);
        checks.check(oom_ins == Status::OutOfMem && list.is_empty() &&
                         list.num_zero_intervals() == 0 && res.live_allocs == 0,
                     "insert_zero_range rolls back all chunks on OOM");

        res.reset();
        auto const ins_ok = list.insert_zero_range(0, 200) == Status::Ok;
        auto const allocs_before = res.live_allocs;

        // Fail during interior split across fresh chunk boundary (index 64 needs
        // chunk 48 for 63 and chunk 64 for 64 & 65).
        res.reset(1);
        auto const oom_rep = list.replace_zero_with_page(64, &frames[0]);
        auto const oom_clr = list.clear_zero_range(64, 80);
        checks.check(ins_ok && oom_rep == Status::OutOfMem && oom_clr == Status::OutOfMem &&
                         res.live_allocs == allocs_before && list.num_zero_intervals() == 1 &&
                         list.num_pages() == 0 && list.is_zero(0) && list.is_zero(64) &&
                         list.is_zero(199),
                     "replace_zero_with_page and clear_zero_range roll back cleanly on OOM");

        list.drain([](PmFrame *) {});
        checks.check(res.live_allocs == 0, "all chunks freed after OOM rollback tests");
    }
}

} // namespace

auto main() -> int {
    SmokeChecks checks{"vm-page-list-smoke"};
    test_slot_move_semantics(checks);
    test_insert_lookup_replace_remove(checks);
    test_range_walks_and_pruning(checks);
    test_splice_list_lifecycle_and_unaligned_transfer(checks);
    test_extensibility_oom_and_consume(checks);
    test_sparse_zero_intervals(checks);
    return checks.verdict();
}
