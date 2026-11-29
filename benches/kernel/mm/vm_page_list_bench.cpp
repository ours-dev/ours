/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Host microbenchmark for VmPageList sparse zero intervals.
//
// Cases:
//   zero-range-4096      mark a 4096-page (16 MiB) range as zero (ns, allocs, live bytes)
//   lookup-in-zero-4096  200,000 pseudo-random lookups across a 4096-page zero range
//   split-zero-4096      replace 1 page in the middle of a 4096-page zero range with a page
//   lookup-pages-1024    200,000 pseudo-random lookups across 1024 real pages (no zero intervals)
#include <ours/mm/vm_page_list.hpp>

#include <chrono>
#include <memory>
#include <string_view>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <ustl/collections/memory_resource.hpp>

namespace ours {
template <typename String, typename FormatArgs>
[[noreturn]]
auto vpanic(String, FormatArgs const &) -> void {
    std::fprintf(stderr, "PANIC\n");
    std::abort();
}

[[noreturn]]
auto vpanic(std::string_view) -> void {
    std::fprintf(stderr, "PANIC\n");
    std::abort();
}
} // namespace ours

namespace {
using Clock = std::chrono::steady_clock;
using ours::PgOff;
using ours::Status;
using ours::mm::PmFrame;
using ours::mm::VmPageList;
using ours::mm::ZoneType;

constexpr usize ZERO_PAGES = 4096;
constexpr usize REAL_PAGES = 1024;
constexpr usize LOOKUP_ITERS = 200'000;
constexpr usize SPLIT_BATCH = 64;
constexpr usize DEFAULT_ROUNDS = 30;

class CountingResource final: public ustl::collections::MemoryResource {
  public:
    explicit CountingResource(MemoryResource &upstream) : m_upstream(upstream) {}

    auto reset_counters() -> void {
        m_alloc_calls = 0;
    }

    [[nodiscard]]
    auto alloc_calls() const -> usize {
        return m_alloc_calls;
    }

    [[nodiscard]]
    auto live_bytes() const -> usize {
        return m_live_bytes;
    }

  private:
    auto do_try_allocate(usize const size, usize const alignment) noexcept
        -> ustl::Result<void *, ustl::collections::Error> override {
        auto res = m_upstream.try_allocate(size, alignment);
        if (res.is_ok()) {
            m_alloc_calls += 1;
            m_live_bytes += size;
        }
        return res;
    }

    auto do_deallocate(void *const pointer, usize const size, usize const alignment) noexcept
        -> void override {
        m_live_bytes -= size;
        m_upstream.deallocate(pointer, size, alignment);
    }

    MemoryResource &m_upstream;
    usize m_alloc_calls = 0;
    usize m_live_bytes = 0;
};

auto emit(bool const csv, char const *const case_name, char const *const metric,
          char const *const unit, double const value) -> void {
    if (csv) {
        std::printf("%s,%s,%s,%.4f\n", case_name, metric, unit, value);
    }
}

auto make_frames(usize const count) -> std::unique_ptr<PmFrame[]> {
    auto frames = std::make_unique<PmFrame[]>(count);
    for (usize i = 0; i < count; ++i) {
        frames[i].init(ZoneType::Normal, 0, 0);
    }
    return frames;
}

auto fill_zero_range(VmPageList &list, PgOff const first, PgOff const last) -> Status {
    return list.insert_zero_range(first, last);
}

auto bench_zero_range_and_lookup(usize const rounds, bool const csv) -> void {
    auto &upstream = *ustl::collections::new_delete_resource();
    auto frames = make_frames(SPLIT_BATCH);
    usize volatile sink = 0;

    for (usize round = 0; round <= rounds; ++round) {
        CountingResource res(upstream);
        VmPageList list(res);
        res.reset_counters();

        auto const t0 = Clock::now();
        auto const status = fill_zero_range(list, 0, ZERO_PAGES);
        auto const t1 = Clock::now();
        if (status != Status::Ok) {
            std::fprintf(stderr, "fill_zero_range failed\n");
            std::abort();
        }

        auto const zero_ns = static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        auto const zero_allocs = static_cast<double>(res.alloc_calls());
        auto const zero_bytes = static_cast<double>(res.live_bytes());

        // Pseudo-random lookups inside the 4096-page zero range.
        usize hits = 0;
        u64 state = 0x9e37'79b9'7f4a'7c15ULL;
        auto const t2 = Clock::now();
        for (usize i = 0; i < LOOKUP_ITERS; ++i) {
            state = state * 6364136223846793005ULL + 1442695040888963407ULL;
            auto const idx = static_cast<PgOff>((state >> 32) % ZERO_PAGES);
            auto const *const slot = list.lookup(idx);
            if (slot != nullptr) {
                hits += 1;
            }
        }
        auto const t3 = Clock::now();
        sink = hits;
        auto const lookup_ns =
            static_cast<double>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t3 - t2).count()) /
            static_cast<double>(LOOKUP_ITERS);

        // Replace SPLIT_BATCH evenly-spaced pages inside the 4096-page zero range.
        auto const t4 = Clock::now();
        for (usize i = 0; i < SPLIT_BATCH; ++i) {
            auto const idx = static_cast<PgOff>(i * (ZERO_PAGES / SPLIT_BATCH) + 32);
            if (list.replace_zero_with_page(idx, &frames[i]) != Status::Ok) {
                std::fprintf(stderr, "replace_zero_with_page failed\n");
                std::abort();
            }
        }
        auto const t5 = Clock::now();
        auto const split_ns =
            static_cast<double>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t5 - t4).count()) /
            static_cast<double>(SPLIT_BATCH);
        auto const post_split_bytes = static_cast<double>(res.live_bytes());

        list.drain([](PmFrame *) {});

        if (round > 0) {
            emit(csv, "zero-range-4096", "ns/range", "ns", zero_ns);
            emit(csv, "zero-range-4096", "allocs/range", "count", zero_allocs);
            emit(csv, "zero-range-4096", "live-bytes/range", "bytes", zero_bytes);
            emit(csv, "lookup-in-zero-4096", "ns/lookup", "ns", lookup_ns);
            emit(csv, "split-zero-4096", "ns/split", "ns", split_ns);
            emit(csv, "split-zero-4096", "live-bytes/after-split", "bytes", post_split_bytes);
        }
    }
    (void)sink;
}

auto bench_lookup_real_pages(usize const rounds, bool const csv) -> void {
    auto frames = make_frames(REAL_PAGES);
    VmPageList list;
    for (usize i = 0; i < REAL_PAGES; ++i) {
        if (list.insert_page(static_cast<PgOff>(i * 2), &frames[i]) != Status::Ok) {
            std::fprintf(stderr, "insert_page failed\n");
            std::abort();
        }
    }

    usize volatile sink = 0;
    for (usize round = 0; round <= rounds; ++round) {
        usize hits = 0;
        u64 state = 0x517c'c1b7'2722'0a95ULL;
        auto const t0 = Clock::now();
        for (usize i = 0; i < LOOKUP_ITERS; ++i) {
            state = state * 6364136223846793005ULL + 1442695040888963407ULL;
            auto const idx = static_cast<PgOff>((state >> 32) % (REAL_PAGES * 2));
            auto const *const slot = list.lookup(idx);
            if (slot != nullptr) {
                hits += 1;
            }
        }
        auto const t1 = Clock::now();
        sink = hits;
        if (round > 0) {
            auto const per_lookup =
                static_cast<double>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) /
                static_cast<double>(LOOKUP_ITERS);
            emit(csv, "lookup-pages-1024", "ns/lookup", "ns", per_lookup);
        }
    }
    (void)sink;
    list.drain([](PmFrame *) {});
}

} // namespace

auto main(int argc, char **argv) -> int {
    bool csv = false;
    usize rounds = DEFAULT_ROUNDS;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "csv") == 0) {
            csv = true;
        } else if (std::strncmp(argv[i], "rounds=", 7) == 0) {
            rounds = static_cast<usize>(std::strtoull(argv[i] + 7, nullptr, 10));
        }
    }

    if (csv) {
        std::printf("case,metric,unit,value\n");
    }
    bench_zero_range_and_lookup(rounds, csv);
    bench_lookup_real_pages(rounds, csv);
    return 0;
}
