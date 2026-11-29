/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Host microbenchmark for ProtectionRanges.
//
// Measures both time (ns) and heap allocation counts/bytes across:
//   init-single         init() of 4096 single-regime mappings
//   lookup-single       page-fault-style single-page lookup on a single-regime mapping
//   protect-full        full-window flag flip (RW <-> RX) on a single-regime mapping
//   protect-guard-512   carving 512 alternating guard pages (1025 regimes) in one mapping
//   lookup-1025-regimes pseudo-random single-page lookups across 1025 regimes
#include <ours/mm/protection_ranges.hpp>

#include <chrono>
#include <vector>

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
using ours::Status;
using ours::VirtAddr;
using ours::mm::MmuFlags;
using ours::mm::ProtectionRanges;

constexpr VirtAddr WINDOW_BASE{0x0040'0000};
constexpr usize PAGE = 0x1000;
constexpr usize INIT_BATCH = 4096;
constexpr usize LOOKUP_SINGLE_ITERS = 200'000;
constexpr usize PROTECT_FULL_ITERS = 50'000;
constexpr usize GUARD_COUNT = 512;
constexpr usize LOOKUP_MULTI_ITERS = 200'000;
constexpr usize DEFAULT_ROUNDS = 30;

constexpr auto RW = MmuFlags::Readable | MmuFlags::Writable;
constexpr auto RX = MmuFlags::Readable | MmuFlags::Executable;
constexpr auto NONE = MmuFlags{};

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

auto emit(bool const csv, char const *const name, char const *const metric, char const *const unit,
          double const value) -> void {
    if (csv) {
        std::printf("%s,%s,%s,%.3f\n", name, metric, unit, value);
    }
}

auto elapsed_ns(Clock::time_point const start) -> double {
    return static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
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

    auto *const upstream = ustl::collections::get_default_resource();
    CountingResource resource(*upstream);
    auto _ = ustl::collections::set_default_resource(&resource);

    if (csv) {
        std::printf("case,metric,unit,value\n");
    }

    volatile u64 sink = 0;

    // 1. init-single: init() 4096 independent single-regime mappings.
    {
        for (usize r = 0; r <= rounds; ++r) {
            std::vector<ProtectionRanges> batch(INIT_BATCH);
            resource.reset_counters();
            auto const start = Clock::now();
            for (usize i = 0; i < INIT_BATCH; ++i) {
                auto const status = batch[i].init(WINDOW_BASE, 16 * PAGE, RW);
                if (status != Status::Ok) {
                    std::fprintf(stderr, "init failed\n");
                    return 1;
                }
            }
            auto const ns = elapsed_ns(start);
            auto const allocs = resource.alloc_calls();
            auto const live = resource.live_bytes();
            if (r > 0) {
                emit(csv, "init-single", "ns/init", "ns", ns / static_cast<double>(INIT_BATCH));
                emit(csv, "init-single", "allocs/init", "count",
                     static_cast<double>(allocs) / static_cast<double>(INIT_BATCH));
                emit(csv, "init-single", "live-bytes/mapping", "bytes",
                     static_cast<double>(live) / static_cast<double>(INIT_BATCH));
            }
        }
    }

    // 2. lookup-single: page-fault-style single-page lookup on single-regime mapping.
    {
        ProtectionRanges ranges;
        if (ranges.init(WINDOW_BASE, 1024 * PAGE, RW) != Status::Ok) {
            return 1;
        }
        for (usize r = 0; r <= rounds; ++r) {
            u64 acc = 0;
            auto const start = Clock::now();
            for (usize i = 0; i < LOOKUP_SINGLE_ITERS; ++i) {
                auto const va = WINDOW_BASE + ((i * 7) & 1023) * PAGE;
                auto enumerator = ranges.make_enumerator(va, PAGE);
                auto const span = enumerator.next();
                acc += static_cast<u64>(std::to_underlying(span.mmuf));
            }
            auto const ns = elapsed_ns(start);
            sink = acc;
            if (r > 0) {
                emit(csv, "lookup-single", "ns/lookup", "ns",
                     ns / static_cast<double>(LOOKUP_SINGLE_ITERS));
            }
        }
    }

    // 3. protect-full: full-window RW <-> RX flips on a single-regime mapping.
    {
        ProtectionRanges ranges;
        if (ranges.init(WINDOW_BASE, 64 * PAGE, RW) != Status::Ok) {
            return 1;
        }
        for (usize r = 0; r <= rounds; ++r) {
            resource.reset_counters();
            auto const start = Clock::now();
            for (usize i = 0; i < PROTECT_FULL_ITERS; ++i) {
                auto flags = RW;
                if ((i & 1) == 0) {
                    flags = RX;
                }
                if (ranges.update(WINDOW_BASE, 64 * PAGE, flags) != Status::Ok) {
                    return 1;
                }
            }
            auto const ns = elapsed_ns(start);
            if (r > 0) {
                emit(csv, "protect-full", "ns/update", "ns",
                     ns / static_cast<double>(PROTECT_FULL_ITERS));
            }
        }
    }

    // 4. protect-guard-512: carve 512 alternating guard pages (1025 regimes).
    {
        constexpr usize TOTAL_PAGES = (GUARD_COUNT * 2 + 1);
        for (usize r = 0; r <= rounds; ++r) {
            ProtectionRanges ranges;
            if (ranges.init(WINDOW_BASE, TOTAL_PAGES * PAGE, RW) != Status::Ok) {
                return 1;
            }
            auto const start = Clock::now();
            for (usize i = 0; i < GUARD_COUNT; ++i) {
                auto const va = WINDOW_BASE + (i * 2 + 1) * PAGE;
                if (ranges.update(va, PAGE, NONE) != Status::Ok) {
                    return 1;
                }
            }
            auto const ns = elapsed_ns(start);
            if (r > 0) {
                emit(csv, "protect-guard-512", "ns/512splits", "ns", ns);
            }
        }
    }

    // 5. lookup-1025-regimes: pseudo-random lookups across 1025 regimes.
    {
        constexpr usize TOTAL_PAGES = (GUARD_COUNT * 2 + 1);
        ProtectionRanges ranges;
        if (ranges.init(WINDOW_BASE, TOTAL_PAGES * PAGE, RW) != Status::Ok) {
            return 1;
        }
        for (usize i = 0; i < GUARD_COUNT; ++i) {
            if (ranges.update(WINDOW_BASE + (i * 2 + 1) * PAGE, PAGE, NONE) != Status::Ok) {
                return 1;
            }
        }
        std::vector<VirtAddr> probes(LOOKUP_MULTI_ITERS);
        u64 rng = 0x9e37'79b9'7f4a'7c15ULL;
        for (usize i = 0; i < LOOKUP_MULTI_ITERS; ++i) {
            rng ^= rng >> 12;
            rng ^= rng << 25;
            rng ^= rng >> 27;
            auto const page = static_cast<usize>((rng * 0x2545'f491'4f6c'dd1dULL) % TOTAL_PAGES);
            probes[i] = WINDOW_BASE + page * PAGE;
        }

        for (usize r = 0; r <= rounds; ++r) {
            u64 acc = 0;
            auto const start = Clock::now();
            for (usize i = 0; i < LOOKUP_MULTI_ITERS; ++i) {
                auto enumerator = ranges.make_enumerator(probes[i], PAGE);
                auto const span = enumerator.next();
                acc += static_cast<u64>(std::to_underlying(span.mmuf));
            }
            auto const ns = elapsed_ns(start);
            sink = acc;
            if (r > 0) {
                emit(csv, "lookup-1025-regimes", "ns/lookup", "ns",
                     ns / static_cast<double>(LOOKUP_MULTI_ITERS));
            }
        }
    }

    _ = ustl::collections::set_default_resource(upstream);
    (void)sink;
    return 0;
}
