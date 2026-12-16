/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `switch.bench`: what one `Thread::Current::yield()` costs when another thread
// of the same CPU is waiting for it. A yield is a reschedule, so this is the
// price of the scheduler's own path -- the pick, the put-back of the thread that
// leaves, the take-up of the one that comes -- with nothing else around it: no
// lock, no timer, no wake-up. It exists to put a number on changes to that path
// (docs/perf/261215/schedule-ref.md is the report that first used it).
//
// Two threads are pinned to one CPU. One of them, the measured one, calls
// yield() `CHUNK` times in a row and notes the time of the whole run; the other
// calls it until it is told to stop. Under round-robin they take turns, so every
// yield of the measured thread is a switch to the other and back. Under Fair a
// yield may return to the thread that made it (the pick can be the same thread),
// which costs less than a switch, so the number is per yield and not per switch.
//
// What it measures, per chunk:
//
//   yield   the time of the chunk over `CHUNK`, in ns with three decimals.
//
// The first `WARM_UP` chunks are run and not kept: the first of them finds the
// code and the data of the path cold.
//
// The metric is a time that rests on the work done and not on a cache or a TLB
// -- no figure of it means anything about a particular processor's -- but it is
// not a hardware number either, and an emulator's is not a smaller copy of one:
// what is run is what the emulator translates, not what a processor's front end
// and branch predictor see. Two runs of the same kernel under one emulator can be
// compared; one emulated number is not a processor's.
//
//   switch.bench [all] [csv] [samples=N]
//
// `csv` also prints every raw sample, one line each, as `switch.bench: csv:
// case,metric,unit,value` (docs/perf/TEMPLATE.md). `samples` is the number of
// chunks kept, 200 if not given.
//
// Needs one CPU: the workers', which the controller shares if it is the only one.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <bench/run.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <heap/new.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using task::Thread;
    using time::SteadyClock;

    /// Yields in one chunk, long against the clock's step.
    constexpr usize CHUNK = 2000;
    constexpr usize WARM_UP = 5;
    constexpr usize DEFAULT_SAMPLES = 200;
    constexpr usize MAX_SAMPLES = 100'000;

    constexpr auto POLL_INTERVAL = Milliseconds(10);
    constexpr auto GIVE_UP_AFTER = Seconds(300);

    constexpr char const *DISCIPLINE = [] {
        if constexpr (SCHED_NORMAL_DISCIPLINE_FAIR) {
            return "fair";
        } else {
            return "rr";
        }
    }();

    struct State {
        std::atomic<bool> stop{false};
        /// How many threads are done with this state; the controller frees it
        /// only once both have said so.
        std::atomic<usize> finished{0};
        usize samples;
        /// Milli-ns per yield, one per chunk kept. Written by the measured
        /// thread before it says it is finished.
        u64 *milli_ns;
    };

    /// Aligned to a boundary a page cannot fall inside: a hot loop that
    /// straddles a page of the emulator's translation runs several times slower,
    /// and which side of the page the loop lands on changes with every other
    /// change to the image (docs/perf/261215/priority-inversion.md, Stage 1).
    [[gnu::noinline, gnu::aligned(256)]]
    auto do_chunk() -> u64 {
        auto const begin = SteadyClock::now();
        for (usize i = 0; i < CHUNK; ++i) {
            Thread::Current::yield();
        }
        auto const end = SteadyClock::now();
        return static_cast<u64>((end - begin).count());
    }

    auto measured_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        for (usize i = 0; i < WARM_UP; ++i) {
            auto _ = do_chunk();
        }
        for (usize i = 0; i < state.samples; ++i) {
            state.milli_ns[i] = do_chunk() * 1000 / CHUNK;
        }
        state.stop.store(true, std::memory_order_release);
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto partner_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        while (!state.stop.load(std::memory_order_acquire)) {
            Thread::Current::yield();
        }
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    [[nodiscard]]
    auto start_on(CpuNum const cpu, char const *const name, Thread::StartRoutine const routine,
                  void *const arg) -> Thread * {
        auto *const thread = Thread::spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            return nullptr;
        }
        thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        auto _ = thread->detach();
        auto _ = thread->resume();
        return thread;
    }

    auto switch_bench(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"switch.bench"};
        options.add<bool>("all").help("run the hardware-only metrics on an emulator too");
        options.add<bool>("csv").help("print the samples as CSV rows");
        options.add<usize>("samples")
            .defaults_to(usize{DEFAULT_SAMPLES})
            .help("how many chunks of yields are kept");
        auto const parsed = options.parse(invocation);
        if (parsed.is_err()) {
            gktl::reject(options, parsed.unwrap_err());
            return 1;
        }
        auto const values = parsed.unwrap();
        auto const samples = values.get<usize>("samples");
        if (samples == 0 || samples > MAX_SAMPLES) {
            log::error("switch.bench: samples takes a number from 1 to {}", MAX_SAMPLES);
            gktl::print_usage(options);
            return 1;
        }
        auto const run = bench::Run("switch.bench", values.get<bool>("all"));
        if (!run.measures("yield", bench::Needs::AnyMachine)) {
            return run.finish();
        }

        // The last online CPU, so that the controller, which started on the
        // first, is not on it when there are two or more.
        auto cpu = CpuNum{};
        Cpu::online_mask().for_each([&cpu](CpuNum const online) { cpu = online; });

        auto *const state = new (mm::ALLOC_KERNEL) State{};
        auto *const milli_ns = new (mm::ALLOC_KERNEL) u64[samples]{};
        if (state == nullptr || milli_ns == nullptr) {
            log::error("switch.bench: no memory for {} samples", samples);
            return 1;
        }
        state->samples = samples;
        state->milli_ns = milli_ns;

        log::info(
            "switch.bench: discipline: {}, {} yields a chunk, {} chunks kept after {} warm-up",
            DISCIPLINE, CHUNK, samples, WARM_UP);

        // The partner first, so the measured thread's first yield has someone
        // to hand the CPU to.
        auto *const partner = start_on(cpu, "switch-bench/partner", partner_routine, state);
        auto *const measured = start_on(cpu, "switch-bench/measured", measured_routine, state);
        if (partner == nullptr || measured == nullptr) {
            log::error("switch.bench: could not start the threads");
            return 1;
        }

        auto const started = SteadyClock::now();
        while (state->finished.load(std::memory_order_acquire) < 2) {
            if (SteadyClock::now() - started > GIVE_UP_AFTER) {
                log::error("switch.bench: the threads did not finish in {} s; leaking the state",
                           duration_cast<Seconds>(GIVE_UP_AFTER).count());
                return 1;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        auto const csv = values.get<bool>("csv");
        for (usize i = 0; i < samples; ++i) {
            if (csv) {
                log::info("switch.bench: csv: {},yield,ns,{}.{:03}", DISCIPLINE, milli_ns[i] / 1000,
                          milli_ns[i] % 1000);
            }
        }
        log::info("switch.bench: {} chunks of {} yields in {} ms", samples, CHUNK,
                  duration_cast<Milliseconds>(SteadyClock::now() - started).count());

        delete[] milli_ns;
        delete state;
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(SwitchBench, "switch.bench", ours::switch_bench,
             "switch.bench [all] [csv] [samples=N]: what one yield costs with another thread of "
             "the CPU waiting for it");
