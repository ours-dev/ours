/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `waitkey.bench`: how long a high-priority thread waits for a Mutex whose holder is itself
// waiting for another Mutex, behind other waiters, once that other Mutex is let go. The order a
// wait queue wakes its waiters in is the order of their keys, and priority inheritance gives the
// holder the high thread's weight while it waits; whether the holder is woken ahead of the
// waiters that came before it is what this measures (docs/perf/261218/wait-queue-key.md is the
// report).
//
// One round, on one CPU (the workers') with the controller on another:
//
//   1. a gate thread takes the gate Mutex and holds it;
//   2. `k` threads ask for the gate one after another and wait: they are ahead in its queue;
//   3. the holder takes the lock Mutex, then asks for the gate and waits behind them;
//   4. the high thread asks for the lock Mutex and waits for the holder, which now carries its
//      weight;
//   5. the gate thread lets go of the gate. A waiter at the head of the queue gets it. If that is
//      the holder, it takes the gate, lets go of the lock and the high thread has it; if it is one
//      of the `k`, that one holds the gate for `SECTION` first, and so does each after it, until
//      the holder's turn comes.
//
// What it measures, per round and case (the number of waiters ahead):
//
//   h wait           from the high thread asking for the lock to holding it. Ms.
//   h after release  from the gate being let go to the high thread holding the lock: the time the
//                    holder took to be woken and to pass the lock on. Ms. With no key that moves
//                    the holder ahead it is `k` times `SECTION` and a little more.
//
// Every thread but the controller is on the one CPU, so nothing runs while another waits for the
// CPU: what is measured is the order of the queue and what a hand-off costs. Each time is one a
// scheduler's own decisions make, and none needs a cache or a TLB, so `bench::Run` marks them
// `AnyMachine`.
//
// Each round allocates its state and joins every thread. The first round is a warm-up: it runs,
// prints its line and is not in the raw rows.
//
//   waitkey.bench [all] [csv] [rounds=N]
//
// `csv` also prints every raw sample, one line each, as `waitkey.bench: csv:
// case,metric,unit,value` (docs/perf/TEMPLATE.md). `rounds` is the number of rounds including the
// warm-up, eleven if not given.
//
// Needs two CPUs: the controller's and the workers'.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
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

    /// The holder and the threads ahead of it are of the default priority. The high thread is
    /// eight levels above: it weighs about five times as much as each of them.
    constexpr usize NORMAL_PRIORITY = task::DEFAULT_PRIORITY;
    constexpr usize HIGH_PRIORITY = task::DEFAULT_PRIORITY + 8;
    static_assert(HIGH_PRIORITY <= task::HIGHEST_PRIORITY);

    constexpr usize MAX_AHEAD = 8;

    /// How many threads are ahead of the holder in the gate's queue, one case each, and the name
    /// of the case.
    struct Config {
        usize ahead;
        char const *name;
    };

    constexpr Config CONFIGS[] = {
        {.ahead = 0, .name = "0-ahead"},
        {.ahead = 2, .name = "2-ahead"},
        {.ahead = 4, .name = "4-ahead"},
    };
    static_assert(CONFIGS[std::size(CONFIGS) - 1].ahead <= MAX_AHEAD);

    /// How long each thread ahead holds the gate: the critical section a waiter that is passed
    /// over makes the holder wait for.
    constexpr auto SECTION = Milliseconds(10);

    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// A thread has to be given the CPU, and to park.
    constexpr auto PARK_WITHIN = Seconds(10);
    constexpr auto JOIN_WITHIN = Seconds(60);

    constexpr usize DEFAULT_ROUNDS = 11;
    constexpr usize MAX_ROUNDS = 1000;

    /// The metrics, in the order a sample prints them.
    constexpr char const *METRICS[] = {"h wait", "h after release"};

    /// Holds the CPU for |duration| by the clock, which is the same on any machine and so is what
    /// a section is made of.
    auto spin_for(Duration const duration) -> void {
        auto const until = SteadyClock::now() + duration;
        while (SteadyClock::now() < until) {
            arch::spin_hint();
        }
    }

    /// One round's state, on the heap and freed only once every thread is joined, so no thread
    /// reads a state that is gone.
    struct Round {
        using TimePoint = decltype(SteadyClock::now());

        /// Nanoseconds since the round was made, which is what every time stamp below is.
        [[nodiscard]]
        auto elapsed_ns() const -> i64 {
            return (SteadyClock::now() - epoch).count();
        }

        sync::Mutex gate;
        sync::Mutex lock;
        TimePoint const epoch = SteadyClock::now();

        /// Set by the gate thread once it holds the gate, and by the controller to let it go.
        std::atomic<bool> gate_held{false};
        std::atomic<bool> let_go{false};

        /// Each written by one thread before it is joined and read by the controller after, so
        /// none needs to be atomic.
        i64 released_ns = 0;
        i64 asked_ns = 0;
        i64 acquired_ns = 0;
    };

    /// Takes the gate, and lets go of it when the controller says.
    auto gate_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        round.gate.acquire();
        round.gate_held.store(true, std::memory_order_release);
        while (!round.let_go.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        round.released_ns = round.elapsed_ns();
        round.gate.release();
        return 0;
    }

    /// Waits for the gate, holds it for a section and lets it go.
    auto ahead_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        round.gate.acquire();
        spin_for(SECTION);
        round.gate.release();
        return 0;
    }

    /// Takes the lock, then waits for the gate behind the threads ahead, and on getting it lets
    /// the lock go first: the high thread is made runnable before anything else can wake.
    auto holder_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        round.lock.acquire();
        round.gate.acquire();
        round.lock.release();
        round.gate.release();
        return 0;
    }

    /// Notes the time it asks for the lock, and the time it has it.
    auto high_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        round.asked_ns = round.elapsed_ns();
        round.lock.acquire();
        round.acquired_ns = round.elapsed_ns();
        round.lock.release();
        return 0;
    }

    /// Starts a thread allowed on |cpu| alone. Null if it could not be made.
    [[nodiscard]]
    auto start_on(CpuNum const cpu, char const *const name, Thread::StartRoutine const entry,
                  void *const arg, usize const priority) -> Thread * {
        auto *const thread = Thread::spawn(name, entry, arg, priority);
        if (thread == nullptr) {
            return nullptr;
        }
        thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        // The thread is new, so it cannot already be running: resume() only says whether it was.
        auto _ = thread->resume();
        return thread;
    }

    auto sleep_for(Duration const duration) -> void {
        // The result says only whether the sleep was cut short, and the interruptible mode is
        // off, so it cannot be.
        auto _ = Thread::Current::sleep_for(duration, task::Interruptible::No);
    }

    /// Waits for |condition| for up to PARK_WITHIN.
    template <typename Condition>
    [[nodiscard]]
    auto wait_for(Condition const &condition) -> bool {
        auto const give_up = SteadyClock::now() + PARK_WITHIN;
        while (!condition()) {
            if (SteadyClock::now() >= give_up) {
                return false;
            }
            sleep_for(POLL_INTERVAL);
        }
        return true;
    }

    [[nodiscard]]
    auto join_thread(Thread *const thread) -> bool {
        return thread->join(nullptr, time::Deadline::at(SteadyClock::now() + JOIN_WITHIN)) ==
               Status::Ok;
    }

    /// The controller kept on one CPU for a scope, so the workers' CPU is not shared with it.
    class Pinned {
      public:
        explicit Pinned(CpuNum const cpu) {
            Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(cpu));
            // The thread moves at its next reschedule, which the sleep is.
            sleep_for(POLL_INTERVAL);
        }

        ~Pinned() {
            Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
        }

        Pinned(Pinned const &) = delete;
        auto operator=(Pinned const &) -> Pinned & = delete;
    };

    /// What one round saw, in microseconds.
    struct Sample {
        u64 h_wait_us = 0;
        u64 h_after_release_us = 0;
    };

    /// One round with |ahead| threads ahead of the holder. False if it could not be set up or a
    /// thread did not join; |out| is then not a sample.
    [[nodiscard]]
    auto run_round(CpuNum const worker_cpu, usize const ahead, Sample &out) -> bool {
        auto *const round = new (mm::ALLOC_KERNEL) Round();
        if (round == nullptr) {
            return false;
        }

        Thread *gate = nullptr;
        Thread *waiting[MAX_AHEAD]{};
        Thread *holder = nullptr;
        Thread *high = nullptr;
        auto ok = true;

        gate = start_on(worker_cpu, "waitkey.bench/gate", gate_routine, round, NORMAL_PRIORITY);
        ok = gate != nullptr &&
             wait_for([round] { return round->gate_held.load(std::memory_order_acquire); });
        for (usize i = 0; i < ahead && ok; ++i) {
            waiting[i] =
                start_on(worker_cpu, "waitkey.bench/ahead", ahead_routine, round, NORMAL_PRIORITY);
            ok = waiting[i] != nullptr &&
                 wait_for([thread = waiting[i]] { return thread->is_state_parked(); });
        }
        if (ok) {
            holder = start_on(worker_cpu, "waitkey.bench/holder", holder_routine, round,
                              NORMAL_PRIORITY);
            ok = holder != nullptr && wait_for([holder] { return holder->is_state_parked(); });
        }
        if (ok) {
            high = start_on(worker_cpu, "waitkey.bench/high", high_routine, round, HIGH_PRIORITY);
            ok = high != nullptr && wait_for([high] { return high->is_state_parked(); });
        }

        // Let the gate go whatever came of the set-up, so that the threads that wait for it end.
        round->let_go.store(true, std::memory_order_release);

        auto joined = true;
        auto const join_named = [&joined](char const *const who, Thread *const thread) {
            if (thread == nullptr || join_thread(thread)) {
                return;
            }
            // A thread that did not join may still read the state, and there is nothing more to
            // do about it here.
            log::error("waitkey.bench: the {} thread did not join", who);
            joined = false;
        };
        join_named("gate", gate);
        join_named("high", high);
        join_named("holder", holder);
        for (auto *const thread: waiting) {
            join_named("ahead", thread);
        }

        if (!joined) {
            return false;
        }
        if (!ok) {
            log::error("waitkey.bench: the round did not get going");
            delete round;
            return false;
        }

        auto const h_wait_ns = round->acquired_ns - round->asked_ns;
        auto const after_release_ns = round->acquired_ns - round->released_ns;
        delete round;
        if (h_wait_ns < 0 || after_release_ns < 0) {
            log::error("waitkey.bench: the time stamps are out of order");
            return false;
        }

        out.h_wait_us = static_cast<u64>(h_wait_ns) / 1000;
        out.h_after_release_us = static_cast<u64>(after_release_ns) / 1000;
        return true;
    }

    /// Where the run's lines go, and whether its raw samples do too.
    struct Output {
        bench::Run const &run;
        bool csv;

        /// One raw sample; |micro| is the value in thousandths.
        auto sample(char const *const config, char const *const metric, char const *const unit,
                    u64 const micro) const -> void {
            if (csv) {
                log::info("{}: csv: {},{},{},{}.{:03}", run.name(), config, metric, unit,
                          micro / 1000, micro % 1000);
            }
        }
    };

    auto report(Output const &out, usize const round, char const *const config, Sample const &s)
        -> void {
        log::info("{}: round {} {}: h wait {}.{:03} ms, h after release {}.{:03} ms",
                  out.run.name(), round, config, s.h_wait_us / 1000, s.h_wait_us % 1000,
                  s.h_after_release_us / 1000, s.h_after_release_us % 1000);
        if (round == 0) {
            return;
        }
        out.sample(config, "h wait", "ms", s.h_wait_us);
        out.sample(config, "h after release", "ms", s.h_after_release_us);
    }

    auto waitkey_bench(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"waitkey.bench"};
        options.add<bool>("all").help("run the hardware-only metrics on an emulator too");
        options.add<bool>("csv").help("print the samples as CSV rows instead of lines");
        options.add<usize>("rounds")
            .defaults_to(usize{DEFAULT_ROUNDS})
            .help("how many rounds each case runs, the warm-up included");
        auto const parsed = options.parse(invocation);
        if (parsed.is_err()) {
            gktl::reject(options, parsed.unwrap_err());
            return 1;
        }
        auto const values = parsed.unwrap();
        auto const rounds = values.get<usize>("rounds");
        if (rounds == 0 || rounds > MAX_ROUNDS) {
            log::error("waitkey.bench: rounds takes a number from 1 to {}", MAX_ROUNDS);
            gktl::print_usage(options);
            return 1;
        }
        auto const run = bench::Run("waitkey.bench", values.get<bool>("all"));
        auto const out = Output{.run = run, .csv = values.get<bool>("csv")};

        CpuNum cpus[2];
        usize found = 0;
        Cpu::online_mask().for_each([&cpus, &found](CpuNum const cpu) {
            if (found < 2) {
                cpus[found++] = cpu;
            }
        });
        if (found < 2) {
            log::info("waitkey.bench: skip  needs 2 online CPUs, {} are", found);
            return run.finish();
        }

        // Times of the scheduler's own decisions, in work an emulator does too: relative figures
        // that mean the same on any machine.
        for (auto const *const metric: METRICS) {
            if (!run.measures(metric, bench::Needs::AnyMachine)) {
                return run.finish();
            }
        }
        if (values.get<bool>("csv") && rounds == 1) {
            log::warn("waitkey.bench: one round is the warm-up alone, and prints no raw rows");
        }

        log::info("waitkey.bench: a section is {} ms, the high thread is {} levels above the rest",
                  SECTION.count(), HIGH_PRIORITY - NORMAL_PRIORITY);

        Pinned const pinned{cpus[0]};
        for (usize round = 0; round < rounds; ++round) {
            for (auto const &config: CONFIGS) {
                Sample sample;
                if (!run_round(cpus[1], config.ahead, sample)) {
                    return 1;
                }
                report(out, round, config.name, sample);
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(WaitKeyBench, "waitkey.bench", ours::waitkey_bench,
             "waitkey.bench [all] [csv] [rounds=N]: how long a high-priority thread waits for a "
             "Mutex whose holder waits for another behind other waiters");
