/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `pmm.bench`: physical frame allocator throughput and SMP scalability bench.
//
// Cases:
//   single-order0-pair      single CPU, tight alloc(0) + free(0) pairs (hot LIFO)
//   single-order0-burst     single CPU, burst of 64 order-0 allocs followed by 64 frees
//   bulk-order0-64          single CPU, alloc_frames_bulk(64) + free_frames(list)
//   single-order2-pair      single CPU, tight alloc(2) + free(2) pairs (16 KiB blocks)
//   contig-16-zero          alloc_frames_contiguous(16, PAGE_SHIFT, Gaf::Zero) + free_frames(list)
//   contig-17-zero          alloc_frames_contiguous(17, PAGE_SHIFT, Gaf::Zero) + free_frames(list)
//   contig-1-align2m-zero   alloc_frames_contiguous(1, 21, Gaf::Zero) + free_frames(list)
//   smp-order0-burst        all online CPUs concurrently doing 16-frame order-0 bursts
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/pm_frame.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <array>
#include <atomic>

#include <arch/spin_hint.hpp>
#include <bench/run.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    constexpr usize DEFAULT_SAMPLES = 20;
    constexpr usize PAIR_ITERS = 1024;
    constexpr usize BURST_SIZE = 64;
    constexpr usize BURST_REPEATS = 16;
    constexpr usize ORDER2_ITERS = 512;
    constexpr usize CONTIG_SMALL_ITERS = 64;
    constexpr usize CONTIG_ALIGN2M_ITERS = 16;
    constexpr usize SMP_BURST_SIZE = 16;
    constexpr usize SMP_BURST_REPEATS = 64;
    constexpr usize MAX_WORKERS = 16;

    auto emit_sample(bool const csv, char const *const case_name, char const *const metric,
                     char const *const unit, u64 const value) -> void {
        if (csv) {
            log::info("pmm.bench: csv,{},{},{},{}", case_name, metric, unit, value);
        }
    }

    auto bench_single_pair(usize const order, usize const iters, usize const samples,
                           bool const csv, char const *const case_name) -> Status {
        u64 total_ns = 0;
        for (usize round = 0; round <= samples; ++round) {
            auto const start = time::SteadyClock::now();
            for (usize i = 0; i < iters; ++i) {
                auto frame = mm::alloc_frames(mm::ALLOC_KERNEL, order);
                if (!frame) {
                    return Status::OutOfMem;
                }
                mm::free_frames(frame.value());
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round > 0) {
                auto const per_pair = elapsed_ns / iters;
                total_ns += per_pair;
                emit_sample(csv, case_name, "ns/pair", "ns", per_pair);
            }
        }
        if (!csv) {
            log::info("pmm.bench: {} ({} rounds): avg {} ns/pair", case_name, samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    auto bench_single_burst(usize const samples, bool const csv) -> Status {
        std::array<mm::PmFrame *, BURST_SIZE> frames{};
        u64 total_ns = 0;
        for (usize round = 0; round <= samples; ++round) {
            auto const start = time::SteadyClock::now();
            for (usize rep = 0; rep < BURST_REPEATS; ++rep) {
                usize got = 0;
                for (; got < BURST_SIZE; ++got) {
                    auto frame = mm::alloc_frames(mm::ALLOC_KERNEL, 0);
                    if (!frame) {
                        for (usize j = 0; j < got; ++j) {
                            mm::free_frames(frames[j]);
                        }
                        return Status::OutOfMem;
                    }
                    frames[got] = frame.value();
                }
                for (usize j = 0; j < BURST_SIZE; ++j) {
                    mm::free_frames(frames[j]);
                }
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round > 0) {
                auto const per_pair = elapsed_ns / (BURST_SIZE * BURST_REPEATS);
                total_ns += per_pair;
                emit_sample(csv, "single-order0-burst", "ns/pair", "ns", per_pair);
            }
        }
        if (!csv) {
            log::info("pmm.bench: single-order0-burst ({} rounds): avg {} ns/pair", samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    auto bench_bulk_order0(usize const samples, bool const csv) -> Status {
        u64 total_ns = 0;
        for (usize round = 0; round <= samples; ++round) {
            auto const start = time::SteadyClock::now();
            for (usize rep = 0; rep < BURST_REPEATS; ++rep) {
                auto list = mm::alloc_frames_bulk(mm::ALLOC_KERNEL, BURST_SIZE);
                if (!list) {
                    return list.unwrap_err();
                }
                mm::free_frames(&list.value());
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round > 0) {
                auto const per_pair = elapsed_ns / (BURST_SIZE * BURST_REPEATS);
                total_ns += per_pair;
                emit_sample(csv, "bulk-order0-64", "ns/pair", "ns", per_pair);
            }
        }
        if (!csv) {
            log::info("pmm.bench: bulk-order0-64 ({} rounds): avg {} ns/pair", samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    auto bench_contiguous(usize const count, usize const align_log2, usize const iters,
                          usize const samples, bool const csv, char const *const case_name)
        -> Status {
        u64 total_ns = 0;
        auto const flags = mm::ALLOC_KERNEL | mm::Gaf::Zero;
        for (usize round = 0; round <= samples; ++round) {
            auto const start = time::SteadyClock::now();
            for (usize iter = 0; iter < iters; ++iter) {
                auto list = mm::alloc_frames_contiguous(flags, count, align_log2);
                if (!list) {
                    return list.unwrap_err();
                }
                mm::free_frames(&list.value());
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round > 0) {
                auto const per_call = elapsed_ns / iters;
                total_ns += per_call;
                emit_sample(csv, case_name, "ns/call", "ns", per_call);
            }
        }
        if (!csv) {
            log::info("pmm.bench: {} ({} rounds): avg {} ns/call", case_name, samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    struct SmpState final {
        std::atomic<usize> ready{0};
        std::atomic<bool> go{false};
        std::atomic<bool> failed{false};
        usize num_workers = 0;
    };

    auto smp_worker(void *const arg) -> i32 {
        auto *const state = static_cast<SmpState *>(arg);
        std::array<mm::PmFrame *, SMP_BURST_SIZE> frames{};

        state->ready.fetch_add(1, std::memory_order_release);
        while (!state->go.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        for (usize rep = 0; rep < SMP_BURST_REPEATS; ++rep) {
            usize got = 0;
            for (; got < SMP_BURST_SIZE; ++got) {
                auto frame = mm::alloc_frames(mm::ALLOC_KERNEL, 0);
                if (!frame) {
                    for (usize j = 0; j < got; ++j) {
                        mm::free_frames(frames[j]);
                    }
                    state->failed.store(true, std::memory_order_relaxed);
                    return 1;
                }
                frames[got] = frame.value();
            }
            for (usize j = 0; j < SMP_BURST_SIZE; ++j) {
                mm::free_frames(frames[j]);
            }
        }
        return 0;
    }

    auto bench_smp_burst(usize const samples, bool const csv) -> Status {
        usize const num_cpus = std::min(Cpu::num_online_cpus(), MAX_WORKERS);
        if (num_cpus < 2) {
            log::info("pmm.bench: skip  smp-order0-burst: needs >= 2 online CPUs");
            return Status::Ok;
        }

        u64 total_ns = 0;
        for (usize round = 0; round <= samples; ++round) {
            SmpState state;
            state.num_workers = num_cpus;
            std::array<task::Thread *, MAX_WORKERS> workers{};

            for (usize i = 0; i < num_cpus; ++i) {
                auto *const thread =
                    task::Thread::spawn("pmm-bench", &smp_worker, &state, task::DEFAULT_PRIORITY);
                if (thread == nullptr) {
                    state.go.store(true, std::memory_order_release);
                    for (usize j = 0; j < i; ++j) {
                        i32 rc = 0;
                        auto _ = workers[j]->join(&rc, time::Deadline::infinite());
                    }
                    return Status::OutOfMem;
                }
                workers[i] = thread;
                auto _ = thread->resume();
            }

            while (state.ready.load(std::memory_order_acquire) < num_cpus) {
                arch::spin_hint();
            }
            auto const start = time::SteadyClock::now();
            state.go.store(true, std::memory_order_release);

            for (usize i = 0; i < num_cpus; ++i) {
                i32 rc = 0;
                auto _ = workers[i]->join(&rc, time::Deadline::infinite());
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (state.failed.load(std::memory_order_relaxed)) {
                return Status::OutOfMem;
            }
            if (round > 0) {
                auto const total_pairs = num_cpus * SMP_BURST_SIZE * SMP_BURST_REPEATS;
                auto const per_pair = elapsed_ns / total_pairs;
                total_ns += per_pair;
                emit_sample(csv, "smp-order0-burst", "ns/pair", "ns", per_pair);
            }
        }
        if (!csv) {
            log::info("pmm.bench: smp-order0-burst ({} CPUs, {} rounds): avg {} ns/pair", num_cpus,
                      samples, total_ns / samples);
        }
        return Status::Ok;
    }

    auto pmm_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"pmm.bench"};
        options.add<bool>("all").help("run hardware-only metrics on an emulator too");
        options.add<bool>("csv").help("emit raw CSV samples for scripts/perf_stats.py");
        options.add<u64>("samples")
            .defaults_to(u64{DEFAULT_SAMPLES})
            .help("number of measured rounds");
        auto const parsed = options.parse(invocation);
        if (parsed.is_err()) {
            gktl::reject(options, parsed.unwrap_err());
            return 1;
        }
        auto const &args = parsed.unwrap();
        auto const csv = args.get<bool>("csv");
        auto const samples = static_cast<usize>(args.get<u64>("samples"));
        if (samples == 0) {
            log::error("pmm.bench: samples must be > 0");
            return 1;
        }

        bench::Run const run("pmm.bench", args.get<bool>("all"));
        if (csv) {
            log::info("pmm.bench: csv,case,metric,unit,value");
        }

        if (run.measures("single-order0-pair", bench::Needs::AnyMachine)) {
            if (auto const status =
                    bench_single_pair(0, PAIR_ITERS, samples, csv, "single-order0-pair");
                status != Status::Ok) {
                log::error("pmm.bench: single-order0-pair failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("single-order0-burst", bench::Needs::AnyMachine)) {
            if (auto const status = bench_single_burst(samples, csv); status != Status::Ok) {
                log::error("pmm.bench: single-order0-burst failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("bulk-order0-64", bench::Needs::AnyMachine)) {
            if (auto const status = bench_bulk_order0(samples, csv); status != Status::Ok) {
                log::error("pmm.bench: bulk-order0-64 failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("single-order2-pair", bench::Needs::AnyMachine)) {
            if (auto const status =
                    bench_single_pair(2, ORDER2_ITERS, samples, csv, "single-order2-pair");
                status != Status::Ok) {
                log::error("pmm.bench: single-order2-pair failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("contig-16-zero", bench::Needs::AnyMachine)) {
            if (auto const status = bench_contiguous(16, PAGE_SHIFT, CONTIG_SMALL_ITERS, samples,
                                                     csv, "contig-16-zero");
                status != Status::Ok) {
                log::error("pmm.bench: contig-16-zero failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("contig-17-zero", bench::Needs::AnyMachine)) {
            if (auto const status = bench_contiguous(17, PAGE_SHIFT, CONTIG_SMALL_ITERS, samples,
                                                     csv, "contig-17-zero");
                status != Status::Ok) {
                log::error("pmm.bench: contig-17-zero failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("contig-1-align2m-zero", bench::Needs::AnyMachine)) {
            if (auto const status = bench_contiguous(1, 21, CONTIG_ALIGN2M_ITERS, samples, csv,
                                                     "contig-1-align2m-zero");
                status != Status::Ok) {
                log::error("pmm.bench: contig-1-align2m-zero failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-order0-burst", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_burst(samples, csv); status != Status::Ok) {
                log::error("pmm.bench: smp-order0-burst failed: {}", to_string(status));
                return 1;
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(PmmBench, "pmm.bench", ours::pmm_bench_command,
             "pmm.bench [csv] [samples=N] [all]: physical frame allocator single-CPU and SMP "
             "throughput");
