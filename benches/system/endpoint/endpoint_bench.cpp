/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// What a send through an endpoint costs a process of its own: the handle table looked up is the
/// process's, not one a kernel benchmark made up. Run from the user shell as `endpoint-bench`.
///
/// The process is client and server both, on two rings. Each case is timed with one thread, then
/// again after a second thread has been started, as in a process whose table several threads use.
/// Samples are printed once all are taken, one CSV line each.

#include <ours/event_ring.hpp>
#include <ours/handle.hpp>
#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>
#include <ours/vma.hpp>

#include <array>
#include <span>
#include <string_view>
#include <utility>

#include <event_ring/descriptor.hpp>
#include <event_ring/mapped_ring.hpp>
#include <ort/debug.hpp>
#include <ort/startup.hpp>

namespace {
using ours::Status;
using ours::Uandle;

using Page = event_ring::SharedRingPage<ours::EVENT_RING_CAPACITY>;
using Ring = event_ring::MappedRingEndpoint<ours::EVENT_RING_CAPACITY>;

constexpr u32 SAMPLES = 30;
constexpr u32 ROUNDS = 64;
constexpr u32 BATCH = ours::EVENT_RING_CAPACITY;

struct Fixture {
    Ring *client = nullptr;
    Ring *server = nullptr;
    Uandle alice = Uandle::Invalid;
    Uandle bob = Uandle::Invalid;
};

/// Submits |count| entries of |ring| and says whether all were taken.
auto submit(Ring const &ring, u32 const count) -> bool {
    u32 submitted = 0;
    u32 ready = 0;
    auto const status = ours::event_ring_enter(
        ring.handle(), count, ours::EventRingEnterOptions::None, &submitted, &ready);
    return status == Status::Ok && submitted == count;
}

/// One call and its answer, three system calls.
auto call(Fixture &fx, u32 const corr) -> bool {
    auto const sqe =
        event_ring::SubmissionEntry::make_send(fx.alice, fx.client->handle(), 1, corr, u64{corr});
    if (!fx.client->push_sq(sqe).has_value() || !submit(*fx.client, 1)) {
        return false;
    }
    auto answered = false;
    auto const requests = fx.server->drain_cq(1, [&](event_ring::CompletionEntry const &cqe) {
        auto const reply =
            event_ring::SubmissionEntry::make_reply(cqe.reply, 1, cqe.correlation_id, u64{0});
        answered = fx.server->push_sq(reply).has_value();
    });
    if (!requests.has_value() || *requests != 1u || !answered || !submit(*fx.server, 1)) {
        return false;
    }
    auto const answers = fx.client->drain_cq(1, [](event_ring::CompletionEntry const &) {});
    return answers.has_value() && *answers == 1u;
}

/// A full ring of one-way messages in one system call, taking the two targets in turn.
auto batch(Fixture &fx, Uandle const first, Uandle const second) -> bool {
    for (u32 i = 0; i < BATCH; ++i) {
        auto const target = (i % 2u) == 0u ? first : second;
        auto const sqe = event_ring::SubmissionEntry::make_one_way(target, 1, i, u64{i});
        if (!fx.client->push_sq(sqe).has_value()) {
            return false;
        }
    }
    if (!submit(*fx.client, BATCH)) {
        return false;
    }
    auto const got = fx.server->drain_cq(BATCH, [](event_ring::CompletionEntry const &) {});
    return got.has_value() && *got == BATCH;
}

enum class Shape : u32 {
    Call,
    SameTarget,
    AlternatingTargets,
    Count,
};

constexpr auto SHAPES = static_cast<u32>(Shape::Count);

auto run_one(Fixture &fx, Shape const shape, u32 const round) -> bool {
    switch (shape) {
        case Shape::Call:
            return call(fx, round);
        case Shape::SameTarget:
            return batch(fx, fx.alice, fx.alice);
        case Shape::AlternatingTargets:
            return batch(fx, fx.alice, fx.bob);
        case Shape::Count:
            break;
    }
    return false;
}

/// Nanoseconds per operation of each sample of each shape.
using Samples = std::array<std::array<u32, SAMPLES>, SHAPES>;

auto measure(Fixture &fx, Samples *const out) -> bool {
    for (u32 shape = 0; shape < SHAPES; ++shape) {
        for (u32 sample = 0; sample < SAMPLES; ++sample) {
            auto const start = ours::clock_get_monotonic();
            for (u32 round = 0; round < ROUNDS; ++round) {
                if (!run_one(fx, static_cast<Shape>(shape), round)) {
                    return false;
                }
            }
            auto const spent = ours::clock_get_monotonic() - start;
            (*out)[shape][sample] = static_cast<u32>(spent / ROUNDS);
        }
    }
    return true;
}

auto print(std::string_view const threads, Samples const &samples) -> void {
    constexpr std::array<std::string_view, SHAPES> NAMES{"call", "batch-one-target",
                                                         "batch-two-targets"};
    for (u32 shape = 0; shape < SHAPES; ++shape) {
        for (auto const value: samples[shape]) {
            char digits[10];
            auto _ = ort::debug_line(
                {NAMES[shape], "-", threads, ",ns/op,ns,", ort::decimal(value, digits)});
        }
    }
}

auto map_ring(Uandle const vma, Uandle *const cap, Page **const page) -> bool {
    Uandle vmo = Uandle::Invalid;
    ours::VirtAddr at{};
    if (ours::event_ring_create(ours::EventRingCreateOptions::None, cap, &vmo) != Status::Ok) {
        return false;
    }
    auto const mapped = ours::vma_map(vma, ours::VmOptions::PermRead | ours::VmOptions::PermWrite,
                                      0, vmo, 0, ours::EVENT_RING_VMO_BYTES, &at);
    auto _ = ours::uandle_close(vmo);
    *page = reinterpret_cast<Page *>(std::to_underlying(at));
    return mapped == Status::Ok;
}

[[noreturn]]
auto second_thread(usize, usize) -> void {
    ours::thread_exit();
}

/// Starts a thread that ends at once, and says how long thread_start took.
auto start_second_thread(Uandle const vma, u32 *const spent) -> bool {
    constexpr auto STACK_SIZE = u64{4 * 4096};
    Uandle thread = Uandle::Invalid;
    Uandle stack = Uandle::Invalid;
    ours::VirtAddr at{};
    if (ours::thread_create(ort::process_self(), "second", sizeof("second") - 1,
                            ours::ThreadCreateOptions::None, &thread) != Status::Ok ||
        ours::vmo_create(STACK_SIZE, ours::VmoOptions::None, &stack) != Status::Ok ||
        ours::vma_map(vma, ours::VmOptions::PermRead | ours::VmOptions::PermWrite, 0, stack, 0,
                      STACK_SIZE, &at) != Status::Ok) {
        return false;
    }
    auto const entry = ours::VirtAddr{reinterpret_cast<usize>(&second_thread)};
    // 16-byte aligned, less the return address a call would have pushed (SysV).
    auto const sp = ours::VirtAddr{std::to_underlying(at + STACK_SIZE) & ~15_usize} - 8;
    auto const start = ours::clock_get_monotonic();
    auto const status = ours::thread_start(thread, entry, sp, 0, 0);
    *spent = static_cast<u32>(ours::clock_get_monotonic() - start);
    return status == Status::Ok;
}

/// Attaches |server_cap|'s ring to a new endpoint and mints the two handles to send through.
auto set_up(Fixture *const fx, Uandle const server_cap) -> bool {
    Uandle endpoint = Uandle::Invalid;
    if (ours::endpoint_create(ours::EndpointCreateOptions::None, &endpoint) != Status::Ok) {
        return false;
    }
    auto const attach = event_ring::SubmissionEntry::make_endpoint_attach(endpoint, server_cap);
    return fx->client->push_sq(attach).has_value() && submit(*fx->client, 1) &&
           ours::uandle_mint(endpoint, ours::Rights::Write, 1, &fx->alice) == Status::Ok &&
           ours::uandle_mint(endpoint, ours::Rights::Write, 2, &fx->bob) == Status::Ok;
}
} // namespace

extern "C" auto main(int /*argc*/, char ** /*argv*/) -> int {
    auto const vma = ort::take_startup_handle(ours::HandleType::VmaRoot, 0);
    Uandle client_cap = Uandle::Invalid;
    Uandle server_cap = Uandle::Invalid;
    Page *client_page = nullptr;
    Page *server_page = nullptr;
    if (!map_ring(vma, &client_cap, &client_page) || !map_ring(vma, &server_cap, &server_page)) {
        auto _ = ort::debug_line("endpoint-bench: FAILED");
        return 1;
    }
    Ring client{*client_page, client_cap};
    Ring server{*server_page, server_cap};
    Fixture fx{.client = &client, .server = &server};
    static Samples ALONE{};
    static Samples SHARED{};
    u32 start_cost = 0;
    if (!set_up(&fx, server_cap) || !measure(fx, &ALONE) ||
        !start_second_thread(vma, &start_cost) || !measure(fx, &SHARED)) {
        auto _ = ort::debug_line("endpoint-bench: FAILED");
        return 1;
    }
    print("1t", ALONE);
    print("2t", SHARED);
    char digits[10];
    auto _ = ort::debug_line({"second-thread-start,ns/op,ns,", ort::decimal(start_cost, digits)});
    auto _ = ort::debug_line("endpoint-bench: done");
    return 0;
}
