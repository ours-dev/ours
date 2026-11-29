/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Host microbenchmark for AllocPolicy::place() (Kind::Interleave) on 32-node
// masks: measures nth_node() scanning cost for low-index vs full-round turns.
#include <ours/mm/priv/alloc_policy.hpp>

#include <chrono>

#include <cstdio>
#include <cstdlib>
#include <cstring>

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
using ours::NodeId;
using ours::NodeMask;
using ours::mm::AllocPolicy;

constexpr usize ITERS = 2'000'000;
constexpr usize DEFAULT_ROUNDS = 30;

auto emit(bool const csv, char const *const name, double const ns) -> void {
    if (csv) {
        std::printf("%s,ns/place,ns,%.3f\n", name, ns);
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

    if (csv) {
        std::printf("case,metric,unit,value\n");
    }

    NodeMask all_nodes;
    all_nodes.set();
    auto const policy = AllocPolicy::interleave(all_nodes);

    volatile u64 sink = 0;

    // 1. interleave-first: always selecting the 0th node out of 32 set bits.
    for (usize r = 0; r <= rounds; ++r) {
        u64 acc = 0;
        usize turn = 0;
        auto const start = Clock::now();
        for (usize i = 0; i < ITERS; ++i) {
            asm volatile("" : "+r"(turn));
            auto const placed = policy.place(NodeId{0}, all_nodes, turn);
            acc += placed.home;
            asm volatile("" : "+r"(acc) : : "memory");
        }
        auto const ns = elapsed_ns(start) / static_cast<double>(ITERS);
        sink = acc;
        if (r > 0) {
            emit(csv, "interleave-first-of-32", ns);
        }
    }

    // 2. interleave-cycle-32: cycling through all 32 nodes in turn.
    for (usize r = 0; r <= rounds; ++r) {
        u64 acc = 0;
        auto const start = Clock::now();
        for (usize i = 0; i < ITERS; ++i) {
            auto const placed = policy.place(NodeId{0}, all_nodes, i);
            acc += placed.home;
            asm volatile("" : "+r"(acc) : : "memory");
        }
        auto const ns = elapsed_ns(start) / static_cast<double>(ITERS);
        sink = acc;
        if (r > 0) {
            emit(csv, "interleave-cycle-32", ns);
        }
    }

    (void)sink;
    return 0;
}
