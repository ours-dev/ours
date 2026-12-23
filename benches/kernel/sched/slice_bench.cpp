/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `slice.bench`: what the length of a time slice is worth, and costs. A short slice gives each
// thread of a busy CPU its turn sooner and switches threads more often; the length is
// `scheduling_period()`, and docs/perf/261222/sched-slice.md is the report.
//
// Threads of the default priority that never stop share one CPU. Each does chunks of register-only
// work, and after every few of them leaves its own mark on the CPU, so it sees when it has just been
// given the CPU back, and how long it was without it. A case is a number of such threads, for a
// window of one second:
//
//   turns         how many times the CPU went from one of them to another. Per second.
//   longest wait  the longest any of them was without the CPU, of the waits that began and ended in
//                 the window. Ms. Not measured with one thread.
//   work          how many chunks they did, all together. Per ms. What the switches cost is the
//                 difference to the case of one thread.
//
// The `sleeper` case adds a thread of the same priority that sleeps 5 ms and works 200 us, over and
// over, as one that answers a device does. Its window is five seconds, so that what it owes for its
// work comes due in the window:
//
//   late          how long after its time each of its wakes ran, one sample per wake. Us.
//
// Under an emulator a slice ends when the host wakes the emulator for it. macOS wakes a process that
// waits up to a quarter of the time late, 2 ms at most, so there a slice of 8 ms takes 10 and one of
// 64 takes 66.
//
// The times are the scheduler's own decisions and need no cache, so `bench::Run` marks them
// `AnyMachine`. `work` holds what the switch itself costs and not what a thread loses by finding
// its cache cold after it, which an emulator does not have.
//
// Each round allocates its state and joins every thread. The first round is a warm-up: it runs,
// prints its lines and is not in the raw rows.
//
//   slice.bench [all] [csv] [rounds=N]
//
// `csv` also prints every raw sample, one line each, as `slice.bench: csv: case,metric,unit,value`
// (docs/perf/TEMPLATE.md). `rounds` is the number of rounds including the warm-up, six if not
// given; a round takes ten seconds.
//
// Needs two CPUs: the controller's and the workers'.
#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <algorithm>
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

    constexpr usize MAX_SPINNERS = 8;
    constexpr auto WINDOW = Seconds(1);
    constexpr auto SLEEPER_WINDOW = Seconds(5);
    /// Every thread has had a turn by then, but for the longest slices.
    constexpr auto SETTLE = Milliseconds(100);
    constexpr auto JOIN_WITHIN = Seconds(60);

    constexpr auto NAP = Milliseconds(5);
    constexpr auto SLEEPER_WORK = Microseconds(200);
    /// More than a window of naps can hold.
    constexpr usize MAX_WAKES = 1024;

    /// Steps of the loop in one chunk, about a microsecond of work.
    constexpr usize CHUNK = 500;
    /// Chunks between two looks at the clock: a small part of any slice.
    constexpr usize CHUNKS_A_LOOK = 64;

    constexpr usize DEFAULT_ROUNDS = 6;
    constexpr usize MAX_ROUNDS = 1000;

    constexpr char const *DISCIPLINE = [] {
        if constexpr (SCHED_NORMAL_DISCIPLINE_FAIR) {
            return "fair";
        } else {
            return "rr";
        }
    }();

    struct Config {
        char const *name;
        usize num_spinners;
        bool has_sleeper;
    };

    constexpr Config CONFIGS[] = {
        {.name = "n1", .num_spinners = 1, .has_sleeper = false},
        {.name = "n2", .num_spinners = 2, .has_sleeper = false},
        {.name = "n4", .num_spinners = 4, .has_sleeper = false},
        {.name = "n8", .num_spinners = 8, .has_sleeper = false},
        {.name = "sleeper-n4", .num_spinners = 4, .has_sleeper = true},
    };

    struct Round;

    struct Spinner {
        Round *round = nullptr;
        Thread *thread = nullptr;
        std::atomic<u64> turns{0};
        std::atomic<u64> chunks{0};
        std::atomic<i64> longest_wait{0};
    };

    struct Round {
        std::atomic<bool> stop{false};
        /// When the window began, zero before that. Nanoseconds.
        std::atomic<i64> window_begin{0};
        /// The spinner that ran last. They share one CPU, so none sees a stale one.
        std::atomic<Spinner *> on_cpu{nullptr};
        Spinner spinners[MAX_SPINNERS];
        usize num_spinners = 0;

        Thread *sleeper = nullptr;
        /// Written by the sleeper alone, and read once it is joined.
        i64 late[MAX_WAKES]{};
        usize num_wakes = 0;
    };

    auto now_ns() -> i64 {
        return static_cast<i64>(SteadyClock::now().time_since_epoch().count());
    }

    auto sleep_for(Duration const duration) -> void {
        auto _ = Thread::Current::sleep_for(duration, task::Interruptible::No);
    }

    /// Register-only work whose cost does not depend on a cache. Not inlined, and aligned to a
    /// boundary a page cannot fall inside: a hot loop that straddles a page of the emulator's
    /// translation runs several times slower, and which side of the page the loop lands on changes
    /// with every other change to the image (docs/perf/261215/priority-inversion.md, Stage 1).
    [[gnu::noinline, gnu::aligned(256)]]
    auto do_chunk(u64 x) -> u64 {
        for (usize i = 0; i < CHUNK; ++i) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
        }
        return x;
    }

    auto spinner_routine(void *const arg) -> i32 {
        auto &self = *static_cast<Spinner *>(arg);
        auto &round = *self.round;
        auto last = i64{0};
        auto x = u64{1};
        while (!round.stop.load(std::memory_order_relaxed)) {
            for (usize i = 0; i < CHUNKS_A_LOOK; ++i) {
                x = do_chunk(x);
            }
            self.chunks.fetch_add(CHUNKS_A_LOOK, std::memory_order_relaxed);

            auto const is_new_turn = round.on_cpu.load(std::memory_order_relaxed) != &self;
            // Read after the look: a CPU taken between the two is seen at the next one, where the
            // reading before it is still the last.
            auto const now = now_ns();
            if (is_new_turn) {
                round.on_cpu.store(&self, std::memory_order_relaxed);
                self.turns.fetch_add(1, std::memory_order_relaxed);
                auto const begin = round.window_begin.load(std::memory_order_relaxed);
                if (begin != 0 && last >= begin) {
                    auto const longest = self.longest_wait.load(std::memory_order_relaxed);
                    self.longest_wait.store(std::max(longest, now - last),
                                            std::memory_order_relaxed);
                }
            }
            last = now;
        }
        // Keeps the work from being left out.
        return static_cast<i32>(x & 1);
    }

    auto sleeper_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        auto x = u64{1};
        while (!round.stop.load(std::memory_order_relaxed)) {
            auto const slept_at = now_ns();
            sleep_for(NAP);
            auto const woke_at = now_ns();
            auto const begin = round.window_begin.load(std::memory_order_relaxed);
            if (begin != 0 && slept_at >= begin && round.num_wakes < MAX_WAKES) {
                round.late[round.num_wakes] = woke_at - slept_at - Nanoseconds(NAP).count();
                round.num_wakes += 1;
            }
            while (now_ns() - woke_at < Nanoseconds(SLEEPER_WORK).count()) {
                x = do_chunk(x);
            }
        }
        return static_cast<i32>(x & 1);
    }

    [[nodiscard]]
    auto start_on(CpuNum const cpu, char const *const name, Thread::StartRoutine const routine,
                  void *const arg) -> Thread * {
        auto *const thread = Thread::spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread != nullptr) {
            thread->set_cpu_affinity_hard(CpuMask::of(cpu));
            auto _ = thread->resume();
        }
        return thread;
    }

    auto join(Thread *const thread) -> bool {
        return thread->join(nullptr, time::Deadline::at(SteadyClock::now() + JOIN_WITHIN)) ==
               Status::Ok;
    }

    /// Keeps the calling thread off the workers' CPU for as long as it lives.
    class ControllerPin {
      public:
        explicit ControllerPin(CpuNum const workers) {
            auto others = Cpu::online_mask();
            others.reset(workers);
            // The thread moves at its next reschedule, which is the settling sleep of a round.
            Thread::Current::get()->set_cpu_affinity_hard(others);
        }
        ControllerPin(ControllerPin const &) = delete;
        auto operator=(ControllerPin const &) -> ControllerPin & = delete;
        ~ControllerPin() {
            Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
        }
    };

    /// What the spinners have counted so far, all together.
    struct Counts {
        u64 turns = 0;
        u64 chunks = 0;
        i64 at = 0;
    };

    auto counts_of(Round const &round) -> Counts {
        Counts counts;
        for (usize i = 0; i < round.num_spinners; ++i) {
            counts.turns += round.spinners[i].turns.load(std::memory_order_relaxed);
            counts.chunks += round.spinners[i].chunks.load(std::memory_order_relaxed);
        }
        counts.at = now_ns();
        return counts;
    }

    /// Prints one sample, |thousandths| of |unit|.
    auto print_sample(bool const csv, Config const &config, char const *const metric,
                      char const *const unit, i64 const thousandths) -> void {
        if (csv) {
            log::info("slice.bench: csv: {}-{},{},{},{}.{:03}", DISCIPLINE, config.name, metric,
                      unit, thousandths / 1000, thousandths % 1000);
        }
    }

    /// Runs |config| once with its workers on |cpu|. False if a thread could not be started, or did
    /// not end; its state is leaked then.
    auto run_round(Config const &config, CpuNum const cpu, bool const csv) -> bool {
        auto *const round = new (mm::ALLOC_KERNEL) Round{};
        if (round == nullptr) {
            log::error("slice.bench: no memory for a round");
            return false;
        }

        auto is_started = true;
        for (; round->num_spinners < config.num_spinners; ++round->num_spinners) {
            auto &spinner = round->spinners[round->num_spinners];
            spinner.round = round;
            spinner.thread = start_on(cpu, "slice-bench/spinner", spinner_routine, &spinner);
            if (spinner.thread == nullptr) {
                is_started = false;
                break;
            }
        }
        if (config.has_sleeper && is_started) {
            round->sleeper = start_on(cpu, "slice-bench/sleeper", sleeper_routine, round);
            is_started = round->sleeper != nullptr;
        }

        sleep_for(SETTLE);
        auto const before = counts_of(*round);
        round->window_begin.store(before.at, std::memory_order_relaxed);
        if (config.has_sleeper) {
            sleep_for(SLEEPER_WINDOW);
        } else {
            sleep_for(WINDOW);
        }
        auto const after = counts_of(*round);
        round->stop.store(true, std::memory_order_relaxed);

        auto is_joined = true;
        for (usize i = 0; i < round->num_spinners; ++i) {
            is_joined = join(round->spinners[i].thread) && is_joined;
        }
        if (round->sleeper != nullptr) {
            is_joined = join(round->sleeper) && is_joined;
        }
        if (!is_joined || !is_started) {
            log::error("slice.bench: {}: a thread did not start or did not end", config.name);
            return false;
        }

        auto const window_us = (after.at - before.at) / 1000;
        auto const turns = static_cast<i64>(after.turns - before.turns);
        auto const chunks = static_cast<i64>(after.chunks - before.chunks);
        auto longest = i64{0};
        for (usize i = 0; i < round->num_spinners; ++i) {
            longest =
                std::max(longest, round->spinners[i].longest_wait.load(std::memory_order_relaxed));
        }
        log::info("slice.bench: {}: {} turns and {} chunks in {} us, longest wait {} us, {} wakes",
                  config.name, turns, chunks, window_us, longest / 1000, round->num_wakes);

        if (config.has_sleeper) {
            for (usize i = 0; i < round->num_wakes; ++i) {
                print_sample(csv, config, "late", "us", round->late[i]);
            }
        } else {
            print_sample(csv, config, "work", "chunks/ms", chunks * 1'000'000 / window_us);
            if (config.num_spinners > 1) {
                print_sample(csv, config, "turns", "1/s", turns * 1'000'000 * 1000 / window_us);
                print_sample(csv, config, "longest wait", "ms", longest / 1000);
            }
        }
        delete round;
        return true;
    }

    auto slice_bench(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"slice.bench"};
        options.add<bool>("all").help("run the hardware-only metrics on an emulator too");
        options.add<bool>("csv").help("print the samples as CSV rows");
        options.add<usize>("rounds")
            .defaults_to(usize{DEFAULT_ROUNDS})
            .help("how many rounds, the warm-up included");
        auto const parsed = options.parse(invocation);
        if (parsed.is_err()) {
            gktl::reject(options, parsed.unwrap_err());
            return 1;
        }
        auto const values = parsed.unwrap();
        auto const rounds = values.get<usize>("rounds");
        if (rounds == 0 || rounds > MAX_ROUNDS) {
            log::error("slice.bench: rounds takes a number from 1 to {}", MAX_ROUNDS);
            gktl::print_usage(options);
            return 1;
        }
        auto const run = bench::Run("slice.bench", values.get<bool>("all"));
        if (!run.measures("slice", bench::Needs::AnyMachine)) {
            return run.finish();
        }
        if (Cpu::num_online_cpus() < 2) {
            log::error("slice.bench: needs two CPUs");
            return 1;
        }

        // The workers on the last CPU, and the controller on any other.
        auto cpu = CpuNum{};
        Cpu::online_mask().for_each([&cpu](CpuNum const online) { cpu = online; });
        auto const pin = ControllerPin(cpu);

        log::info("slice.bench: discipline: {}, a period of {} us, {} rounds with the warm-up",
                  DISCIPLINE, task::scheduling_period().raw() / 1000, rounds);
        for (usize i = 0; i < rounds; ++i) {
            for (auto const &config: CONFIGS) {
                if (!run_round(config, cpu, values.get<bool>("csv") && i > 0)) {
                    return 1;
                }
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(SliceBench, "slice.bench", ours::slice_bench,
             "slice.bench [all] [csv] [rounds=N]: how long a thread of a busy CPU waits for its "
             "turn, and what the turns cost");
