/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `slab.bench`: MemCache (slab allocator) single-CPU, SMP, and cross-CPU
// throughput microbenchmark.
//
// Cases:
//   single-64b-pair      single CPU tight allocate()+free() of 64B objects
//   single-64b-burst     single CPU burst of 64 allocate() + 64 free() (64B)
//   single-1024b-burst   single CPU burst of 32 allocate() + 32 free() (1024B)
//   smp-64b-burst        all online CPUs concurrently doing 64B bursts on one cache
//   smp-cross-cpu-free   producer CPU allocates 64B batches, consumer CPU frees them
#include <ours/cpu.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/object_cache.hpp>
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
#include <ustl/rc.hpp>

namespace ours {
namespace {
    constexpr usize DEFAULT_SAMPLES = 20;
    constexpr usize WARMUP_ROUNDS = 3;
    constexpr usize PAIR_ITERS = 2048;
    constexpr usize BURST64_SIZE = 64;
    constexpr usize BURST64_REPEATS = 32;
    constexpr usize BURST1K_SIZE = 32;
    constexpr usize BURST1K_REPEATS = 32;
    constexpr usize SMP_BURST_SIZE = 64;
    constexpr usize SMP_BURST_REPEATS = 64;
    constexpr usize XCPU_BATCH = 64;
    constexpr usize XCPU_ROUNDS = 64;
    constexpr usize MAX_WORKERS = 16;

    auto emit_sample(bool const csv, char const *const case_name, char const *const metric,
                     char const *const unit, u64 const value) -> void {
        if (csv) {
            log::info("slab.bench: csv,{},{},{},{}", case_name, metric, unit, value);
        }
    }

    auto bench_single_pair(usize const samples, bool const csv) -> Status {
        ustl::Arc<mm::MemCache> cache;
        if (auto const status =
                mm::MemCache::create("slab.bench.64", 64, 8, mm::MemCache::Options::None, &cache);
            status != Status::Ok) {
            return status;
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            auto const start = time::SteadyClock::now();
            for (usize i = 0; i < PAIR_ITERS; ++i) {
                void *const obj = cache->allocate(mm::ALLOC_KERNEL);
                if (obj == nullptr) {
                    return Status::OutOfMem;
                }
                cache->free(obj);
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round >= WARMUP_ROUNDS) {
                auto const per_pair = elapsed_ns / PAIR_ITERS;
                total_ns += per_pair;
                emit_sample(csv, "single-64b-pair", "ns/pair", "ns", per_pair);
            }
        }
        if (!csv) {
            log::info("slab.bench: single-64b-pair ({} rounds): avg {} ns/pair", samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    auto bench_single_burst(usize const obj_size, usize const burst_size, usize const repeats,
                            usize const samples, bool const csv, char const *const case_name)
        -> Status {
        ustl::Arc<mm::MemCache> cache;
        if (auto const status =
                mm::MemCache::create(case_name, obj_size, 8, mm::MemCache::Options::None, &cache);
            status != Status::Ok) {
            return status;
        }

        std::array<void *, BURST64_SIZE> objs{};
        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            auto const start = time::SteadyClock::now();
            for (usize rep = 0; rep < repeats; ++rep) {
                usize got = 0;
                for (; got < burst_size; ++got) {
                    objs[got] = cache->allocate(mm::ALLOC_KERNEL);
                    if (objs[got] == nullptr) {
                        for (usize j = 0; j < got; ++j) {
                            cache->free(objs[j]);
                        }
                        return Status::OutOfMem;
                    }
                }
                for (usize j = 0; j < burst_size; ++j) {
                    cache->free(objs[j]);
                }
            }
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (round >= WARMUP_ROUNDS) {
                auto const per_pair = elapsed_ns / (burst_size * repeats);
                total_ns += per_pair;
                emit_sample(csv, case_name, "ns/pair", "ns", per_pair);
            }
        }
        if (!csv) {
            log::info("slab.bench: {} ({} rounds): avg {} ns/pair", case_name, samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    struct SmpState final {
        mm::MemCache *cache = nullptr;
        std::atomic<usize> ready{0};
        std::atomic<bool> go{false};
        std::atomic<bool> failed{false};
    };

    auto smp_worker(void *const raw) -> i32 {
        auto *const state = static_cast<SmpState *>(raw);
        std::array<void *, SMP_BURST_SIZE> objs{};

        state->ready.fetch_add(1, std::memory_order_release);
        while (!state->go.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        for (usize rep = 0; rep < SMP_BURST_REPEATS; ++rep) {
            usize got = 0;
            for (; got < SMP_BURST_SIZE; ++got) {
                objs[got] = state->cache->allocate(mm::ALLOC_KERNEL);
                if (objs[got] == nullptr) {
                    for (usize j = 0; j < got; ++j) {
                        state->cache->free(objs[j]);
                    }
                    state->failed.store(true, std::memory_order_relaxed);
                    return 1;
                }
            }
            for (usize j = 0; j < SMP_BURST_SIZE; ++j) {
                state->cache->free(objs[j]);
            }
        }
        return 0;
    }

    auto bench_smp_burst(usize const samples, bool const csv) -> Status {
        usize const num_cpus = std::min(Cpu::num_online_cpus(), MAX_WORKERS);
        if (num_cpus < 2) {
            log::info("slab.bench: skip  smp-64b-burst: needs >= 2 online CPUs");
            return Status::Ok;
        }

        ustl::Arc<mm::MemCache> cache;
        if (auto const status = mm::MemCache::create("slab.bench.smp64", 64, 8,
                                                     mm::MemCache::Options::None, &cache);
            status != Status::Ok) {
            return status;
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            SmpState state;
            state.cache = cache.as_ptr_mut();
            std::array<task::Thread *, MAX_WORKERS> workers{};

            for (usize i = 0; i < num_cpus; ++i) {
                auto *const thread =
                    task::Thread::spawn("slab-smp", &smp_worker, &state, task::DEFAULT_PRIORITY);
                if (thread == nullptr) {
                    state.go.store(true, std::memory_order_release);
                    for (usize j = 0; j < i; ++j) {
                        i32 rc = 0;
                        auto _ = workers[j]->join(&rc, time::Deadline::infinite());
                    }
                    return Status::OutOfMem;
                }
                thread->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i)));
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
            if (round >= WARMUP_ROUNDS) {
                auto const total_pairs = num_cpus * SMP_BURST_SIZE * SMP_BURST_REPEATS;
                auto const per_pair = elapsed_ns / total_pairs;
                total_ns += per_pair;
                emit_sample(csv, "smp-64b-burst", "ns/pair", "ns", per_pair);
            }
        }
        if (!csv) {
            log::info("slab.bench: smp-64b-burst ({} CPUs, {} rounds): avg {} ns/pair", num_cpus,
                      samples, total_ns / samples);
        }
        return Status::Ok;
    }

    struct CrossCpuState final {
        mm::MemCache *cache = nullptr;
        std::array<void *, XCPU_BATCH> slots{};
        std::atomic<usize> ready{0};
        std::atomic<bool> go{false};
        std::atomic<bool> full{false};
        std::atomic<bool> done{false};
        std::atomic<bool> failed{false};
    };

    auto cross_producer(void *const raw) -> i32 {
        auto *const state = static_cast<CrossCpuState *>(raw);
        state->ready.fetch_add(1, std::memory_order_release);
        while (!state->go.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        for (usize rep = 0; rep < XCPU_ROUNDS; ++rep) {
            while (state->full.load(std::memory_order_acquire)) {
                arch::spin_hint();
            }
            for (usize i = 0; i < XCPU_BATCH; ++i) {
                state->slots[i] = state->cache->allocate(mm::ALLOC_KERNEL);
                if (state->slots[i] == nullptr) {
                    for (usize j = 0; j < i; ++j) {
                        state->cache->free(state->slots[j]);
                    }
                    state->failed.store(true, std::memory_order_release);
                    state->done.store(true, std::memory_order_release);
                    return 1;
                }
            }
            state->full.store(true, std::memory_order_release);
        }
        while (state->full.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        state->done.store(true, std::memory_order_release);
        return 0;
    }

    auto cross_consumer(void *const raw) -> i32 {
        auto *const state = static_cast<CrossCpuState *>(raw);
        state->ready.fetch_add(1, std::memory_order_release);
        while (!state->go.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        while (true) {
            if (state->full.load(std::memory_order_acquire)) {
                for (usize i = 0; i < XCPU_BATCH; ++i) {
                    state->cache->free(state->slots[i]);
                }
                state->full.store(false, std::memory_order_release);
                continue;
            }
            if (state->done.load(std::memory_order_acquire)) {
                break;
            }
            arch::spin_hint();
        }
        return 0;
    }

    auto bench_cross_cpu_free(usize const samples, bool const csv) -> Status {
        if (Cpu::num_online_cpus() < 2) {
            log::info("slab.bench: skip  smp-cross-cpu-free: needs >= 2 online CPUs");
            return Status::Ok;
        }

        ustl::Arc<mm::MemCache> cache;
        if (auto const status =
                mm::MemCache::create("slab.bench.xcpu", 64, 8, mm::MemCache::Options::None, &cache);
            status != Status::Ok) {
            return status;
        }

        u64 total_ns = 0;
        for (usize round = 0; round < WARMUP_ROUNDS + samples; ++round) {
            CrossCpuState state;
            state.cache = cache.as_ptr_mut();
            auto *const prod =
                task::Thread::spawn("slab-prod", &cross_producer, &state, task::DEFAULT_PRIORITY);
            auto *const cons =
                task::Thread::spawn("slab-cons", &cross_consumer, &state, task::DEFAULT_PRIORITY);
            if (prod == nullptr || cons == nullptr) {
                state.done.store(true, std::memory_order_release);
                state.go.store(true, std::memory_order_release);
                if (prod != nullptr) {
                    i32 rc = 0;
                    auto _ = prod->resume();
                    _ = prod->join(&rc, time::Deadline::infinite());
                }
                if (cons != nullptr) {
                    i32 rc = 0;
                    auto _ = cons->resume();
                    _ = cons->join(&rc, time::Deadline::infinite());
                }
                return Status::OutOfMem;
            }
            prod->set_cpu_affinity_hard(CpuMask::of(CpuNum{0}));
            cons->set_cpu_affinity_hard(CpuMask::of(CpuNum{1}));
            auto _ = prod->resume();
            _ = cons->resume();

            while (state.ready.load(std::memory_order_acquire) < 2) {
                arch::spin_hint();
            }
            auto const start = time::SteadyClock::now();
            state.go.store(true, std::memory_order_release);

            i32 rc = 0;
            _ = prod->join(&rc, time::Deadline::infinite());
            _ = cons->join(&rc, time::Deadline::infinite());
            auto const elapsed_ns = static_cast<u64>(
                duration_cast<Nanoseconds>(time::SteadyClock::now() - start).count());
            if (state.failed.load(std::memory_order_acquire)) {
                return Status::OutOfMem;
            }
            if (round >= WARMUP_ROUNDS) {
                auto const per_pair = elapsed_ns / (XCPU_BATCH * XCPU_ROUNDS);
                total_ns += per_pair;
                emit_sample(csv, "smp-cross-cpu-free", "ns/pair", "ns", per_pair);
            }
        }
        if (!csv) {
            log::info("slab.bench: smp-cross-cpu-free ({} rounds): avg {} ns/pair", samples,
                      total_ns / samples);
        }
        return Status::Ok;
    }

    auto slab_bench_command(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"slab.bench"};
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
            log::error("slab.bench: samples must be > 0");
            return 1;
        }

        bench::Run const run("slab.bench", args.get<bool>("all"));
        if (csv) {
            log::info("slab.bench: csv,case,metric,unit,value");
        }

        if (run.measures("single-64b-pair", bench::Needs::AnyMachine)) {
            if (auto const status = bench_single_pair(samples, csv); status != Status::Ok) {
                log::error("slab.bench: single-64b-pair failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("single-64b-burst", bench::Needs::AnyMachine)) {
            if (auto const status = bench_single_burst(64, BURST64_SIZE, BURST64_REPEATS, samples,
                                                       csv, "single-64b-burst");
                status != Status::Ok) {
                log::error("slab.bench: single-64b-burst failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("single-1024b-burst", bench::Needs::AnyMachine)) {
            if (auto const status = bench_single_burst(1024, BURST1K_SIZE, BURST1K_REPEATS, samples,
                                                       csv, "single-1024b-burst");
                status != Status::Ok) {
                log::error("slab.bench: single-1024b-burst failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-64b-burst", bench::Needs::AnyMachine)) {
            if (auto const status = bench_smp_burst(samples, csv); status != Status::Ok) {
                log::error("slab.bench: smp-64b-burst failed: {}", to_string(status));
                return 1;
            }
        }
        if (run.measures("smp-cross-cpu-free", bench::Needs::AnyMachine)) {
            if (auto const status = bench_cross_cpu_free(samples, csv); status != Status::Ok) {
                log::error("slab.bench: smp-cross-cpu-free failed: {}", to_string(status));
                return 1;
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(SlabBench, "slab.bench", ours::slab_bench_command,
             "slab.bench [csv] [samples=N] [all]: MemCache slab single-CPU, SMP, and cross-CPU "
             "throughput");
