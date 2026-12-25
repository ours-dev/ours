/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The host side of `handlelookup.bench` (handle_lookup_bench.cpp): the same schemes and the same
// cases on the build machine's own processors, whose caches the emulator does not model. CapTable
// and the pinned slot are the code the kernel runs; the handle table is a stand-in, a std::mutex
// around the checks and a std::shared_ptr taken.
//
//   handle-lookup-host-bench [samples]
//
// Prints one CSV row per sample: case,metric,unit,value.
#include <ours/types.hpp>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <cstdio>
#include <cstdlib>

#include "pinned_slot.hpp"
#include <ecs_cap/capability.hpp>

namespace {
using Clock = std::chrono::steady_clock;

constexpr usize THREADS = 4;
constexpr usize LOOKUPS = 100'000;
constexpr usize WARM_UP = 3;
constexpr u64 TABLE = 1;
constexpr u32 READ = 1;

enum class Scheme { Table, Pinned, Cap, Private };

/// Aligned so that no two objects' reference counts share a line: that would be measured as
/// contention between handles that have none.
struct alignas(128) Object {
    u64 payload = 0;
};

struct Entry {
    std::shared_ptr<Object> object;
    u32 generation = 0;
    u64 table = 0;
    u32 rights = 0;
};

struct alignas(128) Line {
    std::atomic<u64> value{0};
};

struct Fixture {
    std::mutex lock;
    Entry entries[THREADS];
    bench::object::PinnedSlot<std::shared_ptr<Object>> slots[THREADS];
    ecs_cap::QuotaLedger<16> quotas;
    ecs_cap::CapTable<64> caps;
    ecs_cap::CapSlotId cap_slots[THREADS];
    Line lines[THREADS];
};

template <Scheme S>
[[nodiscard]]
auto look_up(Fixture &fixture, usize const which, usize const self) -> bool {
    if constexpr (S == Scheme::Table) {
        std::shared_ptr<Object> found;
        {
            std::lock_guard const guard{fixture.lock};
            auto const &entry = fixture.entries[which];
            if (entry.generation == 1 && entry.table == TABLE && (entry.rights & READ) != 0u) {
                found = entry.object;
            }
        }
        return found != nullptr;
    } else if constexpr (S == Scheme::Pinned) {
        std::shared_ptr<Object> found;
        auto &slot = fixture.slots[which];
        if (!slot.pin(1)) {
            return false;
        }
        if (slot.table == TABLE && (slot.rights & READ) != 0u) {
            found = slot.object;
        }
        slot.unpin();
        return found != nullptr;
    } else if constexpr (S == Scheme::Cap) {
        auto const cap = fixture.caps.resolve(fixture.cap_slots[which], ecs_cap::Rights::Send);
        return cap.has_value() && fixture.quotas.is_active(cap->quota);
    } else {
        auto &line = fixture.lines[self].value;
        line.fetch_add(1, std::memory_order_acq_rel);
        line.fetch_add(1, std::memory_order_acq_rel);
        return true;
    }
}

template <Scheme S>
auto run_case(Fixture &fixture, char const *const name, usize const threads, bool const same_handle,
              usize const samples) -> void {
    auto const rounds = WARM_UP + samples;
    std::atomic<usize> arrived{0};
    std::atomic<usize> failures{0};
    std::vector<Clock::time_point> begin(threads * rounds);
    std::vector<Clock::time_point> end(threads * rounds);
    std::vector<std::thread> workers;
    for (usize t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            auto const which = same_handle ? 0 : t;
            for (usize r = 0; r < rounds; ++r) {
                arrived.fetch_add(1, std::memory_order_acq_rel);
                while (arrived.load(std::memory_order_acquire) < threads * (r + 1)) {
                    std::this_thread::yield();
                }
                usize failed = 0;
                begin[r * threads + t] = Clock::now();
                for (usize i = 0; i < LOOKUPS; ++i) {
                    if (!look_up<S>(fixture, which, t)) {
                        ++failed;
                    }
                }
                end[r * threads + t] = Clock::now();
                failures.fetch_add(failed, std::memory_order_relaxed);
            }
        });
    }
    for (auto &worker: workers) {
        worker.join();
    }
    if (failures.load() != 0) {
        std::fprintf(stderr, "%s: %zu lookups failed\n", name,
                     static_cast<size_t>(failures.load()));
        std::exit(1);
    }
    for (usize r = WARM_UP; r < rounds; ++r) {
        auto first = begin[r * threads];
        auto last = end[r * threads];
        for (usize t = 1; t < threads; ++t) {
            first = std::min(first, begin[r * threads + t]);
            last = std::max(last, end[r * threads + t]);
        }
        auto const ns = std::chrono::duration<double, std::nano>(last - first).count() / LOOKUPS;
        std::printf("%s,ns/lookup,ns,%.3f\n", name, ns);
    }
}

template <Scheme S>
auto run_scheme(Fixture &fixture, char const *const one, char const *const own,
                char const *const same, usize const samples) -> void {
    run_case<S>(fixture, one, 1, false, samples);
    run_case<S>(fixture, own, THREADS, false, samples);
    run_case<S>(fixture, same, THREADS, true, samples);
}
} // namespace

auto main(int const argc, char **const argv) -> int {
    auto const samples = argc > 1 ? static_cast<usize>(std::strtoul(argv[1], nullptr, 10)) : 30;
    auto const fixture = std::make_unique<Fixture>();
    auto const root = fixture->quotas.create_root(16);
    if (!root.has_value()) {
        return 1;
    }
    for (usize i = 0; i < THREADS; ++i) {
        auto object = std::make_shared<Object>();
        fixture->entries[i] =
            Entry{.object = object, .generation = 1, .table = TABLE, .rights = READ};
        fixture->slots[i].install(std::move(object), TABLE, READ, 1);
        auto const cap = fixture->caps.insert(
            ecs_cap::Capability::make(ecs_cap::PrimitiveKind::EventRing, ecs_cap::Rights::Send,
                                      static_cast<u32>(i), 1, *root));
        if (!cap.has_value()) {
            return 1;
        }
        fixture->cap_slots[i] = *cap;
    }
    std::printf("case,metric,unit,value\n");
    run_scheme<Scheme::Private>(*fixture, "private-1t", "private-4t-own", "private-4t-same",
                                samples);
    run_scheme<Scheme::Cap>(*fixture, "cap-1t", "cap-4t-own", "cap-4t-same", samples);
    run_scheme<Scheme::Table>(*fixture, "table-1t", "table-4t-own", "table-4t-same", samples);
    run_scheme<Scheme::Pinned>(*fixture, "pinned-1t", "pinned-4t-own", "pinned-4t-same", samples);
    return 0;
}
