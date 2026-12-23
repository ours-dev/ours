/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `inversion.bench`: how long a thread of high priority waits for a Mutex held by a thread of low
// priority, while threads of medium priority keep the CPU busy: what priority inversion costs, and
// what the Mutex's priority inheritance leaves of it (docs/perf/261215/priority-inversion.md is the
// report).
//
// A priority is a weight (`priority_to_weight()`, each level 1.225 times the one below), and a
// weight is read by the Fair discipline only. Under the round-robin discipline every runnable
// thread gets the same slice whatever its weight, so inversion shows up there as the holder's turns
// being shared with the medium threads, not as being outranked by them. Under Fair a medium thread
// outweighs the holder by 1.225^8 = 5.07, so the holder runs one slice in six. Neither starves it
// outright, so the figure is a stretch of the critical section, not a hang.
//
// One round, on one CPU (the workers' CPU) with the controller on another:
//
//   1. the medium threads start and run a register-only loop for good;
//   2. the low thread starts, takes the Mutex and runs `CS_MS` milliseconds'
//      worth of the same loop inside it, publishing how many chunks it has
//      done;
//   3. once it holds the Mutex, the high thread starts. It notes the time and
//      how many chunks the low thread still has to do, then takes the Mutex;
//   4. the low thread notes the time and releases; the high thread notes the
//      time it holds the Mutex.
//
// What it measures, per round and case:
//
//   h wait     from the high thread asking for the Mutex to holding it. Ms.
//   l delay    from the high thread asking to the low thread releasing: the
//              time the holder kept it waiting. Ms.
//   l stretch  l delay over the time the chunks still to do take on a CPU
//              alone, which the same round's control (`alone`) measured: one
//              is no slowdown. Not printed for the control, where it is one by
//              definition. The holder outweighed n times by the threads it
//              shares its CPU with stretches 1 + n.
//   h handoff  from the low thread releasing to the high thread holding. The
//              Mutex is handed to it, so what is in it is the wait to run, not
//              to lock. Ms.
//   l resume   from the high thread asking to the end of the holder's next
//              chunk, for the `elsewhere` cases, where the holder is waiting for
//              the CPU when it is asked for the Mutex: how long the raise takes
//              to get it the CPU. Ms.
//   l stopped  for the same cases, how long the holder had been without the CPU
//              when the high thread asked. Ms. A round in which it had the CPU
//              back by then has an l resume of a chunk or two.
//   chunk      what one chunk took in the round's control, the unit l stretch
//              is in, printed for the control only and kept so that a round
//              the host slowed down can be told. Ns.
//
// The cases are the number of medium threads: none (the control), one and two; and the same one and
// two with the holder started at the high thread's priority (`boosted`). Where the Mutex inherits
// nothing, that is what inheritance would make of the holder, to within 4 percent; where it
// inherits, the holder carries the high thread's weight on top of its own raised one. Under
// round-robin, which reads no priority, the `boosted` cases are a control of their own: they must
// come out as the cases without `boosted`.
//
// The `boost-mid` cases start the holder at the low priority and raise it to the high thread's
// through `Thread::override_base_profile()` once the high thread is waiting, a millisecond after it
// asked: what priority inheritance does, done by hand. Where the Mutex inherits nothing they say
// whether a weight changed while a thread runs reaches its CPU's run queue, which the `boosted`
// cases (a weight set before the thread starts) cannot. Where it inherits, every case with a medium
// thread has a raised holder, so they cannot say; the raise adds to the inherited weight.
//
// In all of those the high thread asks on the holder's own CPU, which then picks again because the
// high thread parks there, whatever the raise does. In the `elsewhere` cases it asks from the
// controller's CPU, and only once the holder has lost the CPU to a medium thread, so nothing but the
// raise can make the holder's CPU pick before the medium thread's turn is over. What the raise can
// do depends on when it comes. The holder has just had a turn it was not owed, and is owed service
// again only after the medium threads have had many. So each round asks at another point of that
// wait, PHASE a medium thread after the last, PHASES of them in turn: from the worst for the holder
// to the best.
//
// Every metric is a time the scheduler's own clock-driven decisions make and no cache or TLB
// figure, so none needs real hardware; a slice is long against the emulator's own noise because
// `CS_MS` is.
//
// Each round of a case allocates its state and joins every thread. The first round is a warm-up: it
// runs, prints its line and is not in the raw rows.
//
//   inversion.bench [all] [csv] [rounds=N]
//
// `csv` also prints every raw sample, one line each, as `inversion.bench: csv:
// case,metric,unit,value` (docs/perf/TEMPLATE.md). `rounds` is the number of rounds including the
// warm-up, eleven if not given.
//
// Needs two CPUs: the controller's and the workers'.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/mutex.hpp>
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
#include <ustl/option.hpp>

namespace ours {
namespace {
    using task::Thread;
    using time::SteadyClock;

    /// Eight levels apart, so a medium thread outweighs the low one 1.225^8 = 5.07 times and the
    /// high thread outweighs the medium one as much. The low one is above the idle priority.
    constexpr usize LOW_PRIORITY = 8;
    constexpr usize MEDIUM_PRIORITY = 16;
    constexpr usize HIGH_PRIORITY = 24;
    static_assert(LOW_PRIORITY > task::IDLE_PRIORITY);
    static_assert(LOW_PRIORITY < MEDIUM_PRIORITY);
    static_assert(MEDIUM_PRIORITY < HIGH_PRIORITY);
    static_assert(HIGH_PRIORITY <= task::HIGHEST_PRIORITY);

    constexpr usize MAX_MEDIUM = 2;

    /// Steps of the loop between two counts of it: the unit of work a
    /// critical section is made of.
    constexpr usize CHUNK = 500;

    /// What the critical section takes on a CPU alone. Many slices, or the
    /// holder could finish inside the one it started in and show no inversion
    /// at all under round-robin.
    constexpr usize CS_MS = 300;
    constexpr usize CALIBRATION_MS = 400;

    /// Long enough for the medium threads to be running when the low thread
    /// starts.
    constexpr auto SETTLE = Milliseconds(100);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// From the high thread asking for the Mutex to the holder being raised:
    /// long enough for it to have parked on the Mutex, short against a
    /// critical section.
    constexpr auto BOOST_DELAY = Milliseconds(1);
    /// Many chunks, and far less than the holder waits for once the medium
    /// threads, five times its weight, have the CPU: most of that is still
    /// ahead when the high thread asks from another CPU.
    constexpr auto STOPPED_FOR = Milliseconds(5);
    /// The low thread has to be given the CPU, behind the mediums.
    constexpr auto HOLD_WITHIN = Seconds(10);
    constexpr auto JOIN_WITHIN = Seconds(60);

    constexpr usize DEFAULT_ROUNDS = 11;
    constexpr usize MAX_ROUNDS = 1000;

    /// The high thread has to arrive while the low one still has most of its
    /// critical section to do, or the round says nothing about it.
    constexpr u64 LATE_DIVISOR = 10;

    constexpr u64 SEED = 0x9e3779b97f4a7c15ULL;

    /// Which discipline this kernel was built with, for the line that starts
    /// a run: the numbers mean different things under each.
    constexpr char const *DISCIPLINE = [] {
        if constexpr (SCHED_NORMAL_DISCIPLINE_FAIR) {
            return "fair";
        } else {
            return "rr";
        }
    }();

    /// The metrics, in the order a sample prints them.
    constexpr char const *METRICS[] = {"h wait",   "l delay",   "l stretch", "h handoff",
                                       "l resume", "l stopped", "chunk"};

    /// One case: how many medium threads run, and the priority the holder runs
    /// at.
    struct Config {
        char const *name;
        usize mediums;
        usize holder_priority;
        /// The priority the holder is raised to once the high thread waits for
        /// the Mutex, or zero for no raise.
        usize boost_priority = 0;
        /// Whether the high thread runs on the controller's CPU, and asks once
        /// the holder waits for its own.
        bool is_high_elsewhere = false;
    };

    /// Where in the holder's wait for the CPU the high thread asks from elsewhere. A holder
    /// outweighed 5.07 times by each medium thread waits 325 ms a medium thread for its next turn.
    /// The step goes into neither a slice nor two, so that the points fall all over the medium
    /// threads' turns and not at the same place in each.
    constexpr usize PHASES = 10;
    constexpr usize PHASE_MS = 29;

    /// The `boosted` cases run the holder at the high thread's priority from the start. Where the
    /// Mutex inherits nothing, that is what inheritance would make of it while the high thread
    /// waits, to within 4 percent (it adds the high thread's weight to its own), so they are the
    /// most inheritance could win back. Where it inherits, the holder carries the high thread's
    /// weight on top of its own raised one.
    constexpr Config CONFIGS[] = {
        {.name = "alone", .mediums = 0, .holder_priority = LOW_PRIORITY},
        {.name = "1-medium", .mediums = 1, .holder_priority = LOW_PRIORITY},
        {.name = "2-medium", .mediums = 2, .holder_priority = LOW_PRIORITY},
        {.name = "1-medium-boosted", .mediums = 1, .holder_priority = HIGH_PRIORITY},
        {.name = "2-medium-boosted", .mediums = 2, .holder_priority = HIGH_PRIORITY},
        {.name = "1-medium-boost-mid",
         .mediums = 1,
         .holder_priority = LOW_PRIORITY,
         .boost_priority = HIGH_PRIORITY},
        {.name = "2-medium-boost-mid",
         .mediums = 2,
         .holder_priority = LOW_PRIORITY,
         .boost_priority = HIGH_PRIORITY},
        {.name = "1-medium-elsewhere",
         .mediums = 1,
         .holder_priority = LOW_PRIORITY,
         .is_high_elsewhere = true},
        {.name = "2-medium-elsewhere",
         .mediums = 2,
         .holder_priority = LOW_PRIORITY,
         .is_high_elsewhere = true},
    };

    /// The unit of work, one loop of register-only steps whose cost does not depend on a cache.
    ///
    /// Not inlined and aligned past its own size, so that the loop never straddles a page. An
    /// emulator that translates code a block at a time chains one block to the next only within a
    /// page; a loop that crosses one goes back to the emulator's lookup on every pass, which costs
    /// eight times what a chunk does (6.3 us against 0.75 us under round-robin). Where the loop
    /// falls is otherwise the linker's to say, and moves with every change to the kernel.
    [[gnu::noinline, gnu::aligned(256)]]
    auto do_chunk(u64 x) -> u64 {
        for (usize i = 0; i < CHUNK; ++i) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
        }
        return x;
    }

    /// A thread that does chunks until it is told to stop: a medium thread, or
    /// the one that calibrates.
    struct Spinner {
        std::atomic<bool> const *stop = nullptr;
        /// Written by the spinner alone.
        std::atomic<u64> iterations{0};
        /// Written and never read: it keeps the loop from being optimised
        /// away.
        std::atomic<u64> sink{0};
    };

    /// One chunk and its count, the same steps for every thread that does
    /// chunks, so that a chunk costs the same in the critical section as in the
    /// calibration that measures it.
    auto step(Spinner &spinner, u64 const x) -> u64 {
        auto const next = do_chunk(x);
        spinner.sink.store(next, std::memory_order_relaxed);
        spinner.iterations.store(spinner.iterations.load(std::memory_order_relaxed) + 1,
                                 std::memory_order_relaxed);
        return next;
    }

    auto spin_routine(void *const arg) -> i32 {
        auto &spinner = *static_cast<Spinner *>(arg);
        auto x = SEED;
        while (!spinner.stop->load(std::memory_order_acquire)) {
            x = step(spinner, x);
        }
        return 0;
    }

    /// One round's state, on the heap and freed only once every thread is
    /// joined, so no thread reads a state that is gone.
    struct Round {
        using TimePoint = decltype(SteadyClock::now());

        explicit Round(u64 const chunks) : cs_chunks(chunks) {
            for (auto &spinner: mediums) {
                spinner.stop = &stop;
            }
        }

        /// Nanoseconds since the round was made, which is what every time
        /// stamp below is.
        [[nodiscard]]
        auto elapsed_ns() const -> i64 {
            return (SteadyClock::now() - epoch).count();
        }

        lockdep::Lock<sync::Mutex> mutex{lockdep::lock_class<struct InversionBenchLock>()};
        TimePoint const epoch = SteadyClock::now();
        u64 const cs_chunks;
        std::atomic<bool> stop{false};
        Spinner mediums[MAX_MEDIUM];

        /// Set by the low thread once it holds |mutex|, and its progress.
        std::atomic<bool> l_holding{false};
        Spinner low;

        /// Set by the high thread when it is about to ask for |mutex|.
        std::atomic<bool> h_asking{false};

        /// Each written by one thread before it is joined and read by the
        /// controller after, so none needs to be atomic.
        i64 l_released_ns = 0;
        /// When the holder first ended a chunk with the high thread asking.
        i64 l_resumed_ns = 0;
        i64 h_arrived_ns = 0;
        i64 h_acquired_ns = 0;
        u64 h_chunks_left = 0;
    };

    /// The low thread: takes the Mutex, does the critical section's chunks,
    /// notes the time and releases at the end of the scope.
    auto low_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        Guard guard{round.mutex};
        round.l_holding.store(true, std::memory_order_release);
        auto x = SEED;
        for (u64 done = 0; done < round.cs_chunks; ++done) {
            x = step(round.low, x);
            if (round.l_resumed_ns == 0 && round.h_asking.load(std::memory_order_relaxed)) {
                round.l_resumed_ns = round.elapsed_ns();
            }
        }
        round.l_released_ns = round.elapsed_ns();
        return 0;
    }

    /// The high thread: notes when it asks, and how much the holder has left,
    /// and when it gets the Mutex.
    auto high_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        round.h_chunks_left =
            round.cs_chunks - round.low.iterations.load(std::memory_order_relaxed);
        round.h_arrived_ns = round.elapsed_ns();
        round.h_asking.store(true, std::memory_order_release);
        Guard guard{round.mutex};
        round.h_acquired_ns = round.elapsed_ns();
        return 0;
    }

    auto sleep_for(Duration const duration) -> void {
        // The result says only whether the sleep was cut short, and the
        // interruptible mode is off, so it cannot be.
        auto _ = Thread::Current::sleep_for(duration, task::Interruptible::No);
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
        // The thread is new, so it cannot already be running: resume() only
        // says whether it was.
        auto _ = thread->resume();
        return thread;
    }

    /// What a thread that did not join is doing, for the line that says so.
    auto state_name(Thread *const thread) -> char const * {
        if (thread->is_state_running()) {
            return "running";
        }
        if (thread->is_state_ready()) {
            return "ready";
        }
        if (thread->is_state_parked()) {
            return "parked";
        }
        if (thread->is_state_sleeping()) {
            return "sleeping";
        }
        if (thread->is_state_dead()) {
            return "dead";
        }
        return "in another state";
    }

    [[nodiscard]]
    auto join_thread(Thread *const thread) -> bool {
        return thread->join(nullptr, time::Deadline::at(SteadyClock::now() + JOIN_WITHIN)) ==
               Status::Ok;
    }

    /// The controller kept on one CPU for a scope, so the workers' CPU is not
    /// shared with it.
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

    struct Calibrator {
        Calibrator() {
            spinner.stop = &stop;
        }

        std::atomic<bool> stop{false};
        Spinner spinner;
    };

    /// What one chunk takes on |cpu| alone, in nanoseconds: one spinner, for
    /// |window_ms| by the clock. Zero if it could not be measured.
    [[nodiscard]]
    auto calibrate(CpuNum const cpu, usize const window_ms) -> u64 {
        // On the heap, as the round's are, and freed only once the thread is
        // joined.
        auto *const state = new (mm::ALLOC_KERNEL) Calibrator();
        if (state == nullptr) {
            return 0;
        }
        auto *const thread = start_on(cpu, "inversion.bench/calibrate", spin_routine,
                                      &state->spinner, MEDIUM_PRIORITY);
        if (thread == nullptr) {
            delete state;
            return 0;
        }
        sleep_for(SETTLE);
        auto const chunks_before = state->spinner.iterations.load(std::memory_order_relaxed);
        auto const started = SteadyClock::now();
        sleep_for(Milliseconds(window_ms));
        auto const chunks =
            state->spinner.iterations.load(std::memory_order_relaxed) - chunks_before;
        auto const elapsed_ns = static_cast<u64>((SteadyClock::now() - started).count());
        state->stop.store(true, std::memory_order_release);
        if (!join_thread(thread)) {
            return 0;
        }
        delete state;
        if (chunks == 0) {
            return 0;
        }
        return elapsed_ns / chunks;
    }

    /// What one round saw.
    struct Sample {
        /// Microseconds.
        u64 h_wait_us = 0;
        u64 l_delay_us = 0;
        u64 h_handoff_us = 0;
        u64 l_resume_us = 0;
        u64 l_stopped_us = 0;
        /// Thousandths.
        u64 stretch_milli = 0;
        u64 chunks_left = 0;
        /// What a chunk took in the round's control.
        u64 chunk_ns = 0;
    };

    /// Waits for |flag| for up to HOLD_WITHIN.
    [[nodiscard]]
    auto wait_for(std::atomic<bool> const &flag) -> bool {
        auto const give_up = SteadyClock::now() + HOLD_WITHIN;
        while (!flag.load(std::memory_order_acquire)) {
            if (SteadyClock::now() >= give_up) {
                return false;
            }
            sleep_for(POLL_INTERVAL);
        }
        return true;
    }

    /// Waits for |spinner| to have made no progress for STOPPED_FOR: it has lost its CPU to another
    /// thread. When it made its last, or nothing if it did not stop within HOLD_WITHIN.
    [[nodiscard]]
    auto wait_until_stopped(Spinner const &spinner) -> ustl::Option<Round::TimePoint> {
        auto const give_up = SteadyClock::now() + HOLD_WITHIN;
        auto last = spinner.iterations.load(std::memory_order_relaxed);
        auto since = SteadyClock::now();
        while (SteadyClock::now() < give_up) {
            sleep_for(POLL_INTERVAL);
            auto const now = spinner.iterations.load(std::memory_order_relaxed);
            if (now != last) {
                last = now;
                since = SteadyClock::now();
            } else if (SteadyClock::now() - since >= STOPPED_FOR) {
                return ustl::some(since);
            }
        }
        return ustl::NONE;
    }

    /// One round of |config|, with the threads on |worker_cpu|, or the high one on |controller_cpu|
    /// where the case has it so, asking in phase |phase| of the holder's wait. False if the round could not be set up or a
    /// thread did not join; |out| is then not a sample.
    [[nodiscard]]
    auto run_round(CpuNum const controller_cpu, CpuNum const worker_cpu, Config const &config,
                   usize const phase, u64 const cs_chunks, u64 const unit_ns, Sample &out) -> bool {
        auto *const round = new (mm::ALLOC_KERNEL) Round(cs_chunks);
        if (round == nullptr) {
            return false;
        }

        Thread *mediums[MAX_MEDIUM]{};
        Thread *low = nullptr;
        Thread *high = nullptr;
        i64 stopped_ns = 0;
        auto ok = true;

        for (usize i = 0; i < config.mediums && ok; ++i) {
            mediums[i] = start_on(worker_cpu, "inversion.bench/medium", spin_routine,
                                  &round->mediums[i], MEDIUM_PRIORITY);
            ok = mediums[i] != nullptr;
        }
        if (ok) {
            sleep_for(SETTLE);
            low = start_on(worker_cpu, "inversion.bench/low", low_routine, round,
                           config.holder_priority);
            ok = low != nullptr && wait_for(round->l_holding);
        }
        if (ok) {
            auto high_cpu = worker_cpu;
            if (config.is_high_elsewhere) {
                high_cpu = controller_cpu;
                auto const stopped = wait_until_stopped(round->low);
                ok = stopped.is_some();
                if (ok) {
                    stopped_ns = (*stopped - round->epoch).count();
                    auto const ask_at = *stopped + Milliseconds(phase * PHASE_MS * config.mediums);
                    if (auto const now = SteadyClock::now(); now < ask_at) {
                        sleep_for(ask_at - now);
                    }
                }
            }
            if (ok) {
                high =
                    start_on(high_cpu, "inversion.bench/high", high_routine, round, HIGH_PRIORITY);
                ok = high != nullptr;
            }
        }
        if (ok && config.boost_priority != 0) {
            ok = wait_for(round->h_asking);
            if (ok) {
                sleep_for(BOOST_DELAY);
                low->override_base_profile(
                    task::BaseProfile(static_cast<i32>(config.boost_priority)));
            }
        }

        auto joined = true;
        auto const join_named = [&joined, &config](char const *const who, Thread *const thread) {
            if (thread == nullptr || join_thread(thread)) {
                return;
            }
            // A thread that did not join may still read the state, and there
            // is nothing more to do about it here.
            log::error("inversion.bench: {}: the {} thread did not join, it is {}, on cpu {}",
                       config.name, who, state_name(thread),
                       static_cast<usize>(thread->curr_cpu()));
            joined = false;
        };
        join_named("high", high);
        join_named("low", low);
        round->stop.store(true, std::memory_order_release);
        for (auto *const medium: mediums) {
            join_named("medium", medium);
        }

        if (!joined) {
            return false;
        }
        if (!ok) {
            log::error("inversion.bench: {}: the round did not get going", config.name);
            delete round;
            return false;
        }

        auto const left = round->h_chunks_left;
        if (left < cs_chunks / LATE_DIVISOR) {
            log::error("inversion.bench: {}: the high thread arrived with {} of {} chunks left",
                       config.name, left, cs_chunks);
            delete round;
            return false;
        }

        auto const l_delay_ns = round->l_released_ns - round->h_arrived_ns;
        auto const h_wait_ns = round->h_acquired_ns - round->h_arrived_ns;
        auto const h_handoff_ns = round->h_acquired_ns - round->l_released_ns;
        auto const l_resume_ns = round->l_resumed_ns - round->h_arrived_ns;
        auto const l_stopped_ns = round->h_arrived_ns - stopped_ns;
        delete round;
        if (l_delay_ns < 0 || h_wait_ns < 0 || h_handoff_ns < 0 || l_resume_ns < 0) {
            log::error("inversion.bench: {}: the time stamps are out of order", config.name);
            return false;
        }

        out.h_wait_us = static_cast<u64>(h_wait_ns) / 1000;
        out.l_delay_us = static_cast<u64>(l_delay_ns) / 1000;
        out.h_handoff_us = static_cast<u64>(h_handoff_ns) / 1000;
        out.l_resume_us = static_cast<u64>(l_resume_ns) / 1000;
        if (config.is_high_elsewhere) {
            out.l_stopped_us = static_cast<u64>(l_stopped_ns) / 1000;
        }
        out.chunks_left = left;
        if (config.mediums == 0) {
            // The control is the unit the others are measured in.
            out.chunk_ns = static_cast<u64>(l_delay_ns) / left;
            out.stretch_milli = 1000;
        } else {
            out.chunk_ns = unit_ns;
            out.stretch_milli = static_cast<u64>(l_delay_ns) * 1000 / (left * unit_ns);
        }
        return true;
    }

    /// Where the run's lines go, and whether its raw samples do too.
    struct Output {
        bench::Run const &run;
        bool csv;

        /// One raw sample; |milli| is the value in thousandths.
        auto sample(char const *const config, char const *const metric, char const *const unit,
                    u64 const milli) const -> void {
            if (csv) {
                log::info("{}: csv: {},{},{},{}.{:03}", run.name(), config, metric, unit,
                          milli / 1000, milli % 1000);
            }
        }
    };

    auto report(Output const &out, usize const round, Config const &config, Sample const &s)
        -> void {
        log::info("{}: round {} {}: h wait {}.{:03} ms, l delay {}.{:03} ms, l stretch {}.{:03}, "
                  "h handoff {}.{:03} ms, l resume {}.{:03} ms, l stopped {}.{:03} ms, {} chunks "
                  "left, {} ns a chunk",
                  out.run.name(), round, config.name, s.h_wait_us / 1000, s.h_wait_us % 1000,
                  s.l_delay_us / 1000, s.l_delay_us % 1000, s.stretch_milli / 1000,
                  s.stretch_milli % 1000, s.h_handoff_us / 1000, s.h_handoff_us % 1000,
                  s.l_resume_us / 1000, s.l_resume_us % 1000, s.l_stopped_us / 1000,
                  s.l_stopped_us % 1000, s.chunks_left, s.chunk_ns);
        if (round == 0) {
            return;
        }
        out.sample(config.name, "h wait", "ms", s.h_wait_us);
        out.sample(config.name, "l delay", "ms", s.l_delay_us);
        out.sample(config.name, "h handoff", "ms", s.h_handoff_us);
        if (config.mediums == 0) {
            out.sample(config.name, "chunk", "ns", s.chunk_ns * 1000);
        } else {
            out.sample(config.name, "l stretch", "x", s.stretch_milli);
        }
        if (config.is_high_elsewhere) {
            out.sample(config.name, "l resume", "ms", s.l_resume_us);
            out.sample(config.name, "l stopped", "ms", s.l_stopped_us);
        }
    }

    auto inversion_bench(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"inversion.bench"};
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
            log::error("inversion.bench: rounds takes a number from 1 to {}", MAX_ROUNDS);
            gktl::print_usage(options);
            return 1;
        }
        auto const run = bench::Run("inversion.bench", values.get<bool>("all"));
        auto const out = Output{.run = run, .csv = values.get<bool>("csv")};

        CpuNum cpus[2];
        usize found = 0;
        Cpu::online_mask().for_each([&cpus, &found](CpuNum const cpu) {
            if (found < 2) {
                cpus[found++] = cpu;
            }
        });
        if (found < 2) {
            log::info("inversion.bench: skip  needs 2 online CPUs, {} are", found);
            return run.finish();
        }

        // Times of the scheduler's own decisions, in work an emulator does
        // too: relative figures that mean the same on any machine.
        for (auto const *const metric: METRICS) {
            if (!run.measures(metric, bench::Needs::AnyMachine)) {
                return run.finish();
            }
        }
        if (values.get<bool>("csv") && rounds == 1) {
            log::warn("inversion.bench: one round is the warm-up alone, and prints no raw rows");
        }

        log::info("inversion.bench: discipline: {}, priorities low {} medium {} high {}",
                  DISCIPLINE, LOW_PRIORITY, MEDIUM_PRIORITY, HIGH_PRIORITY);

        Pinned const pinned{cpus[0]};
        auto const chunk_ns = calibrate(cpus[1], CALIBRATION_MS);
        if (chunk_ns == 0) {
            log::error("inversion.bench: the calibration thread did not run");
            return 1;
        }
        // Measured once, to size the critical section: the same number of
        // chunks in every round, so that the rounds do the same work. What a
        // chunk costs in a round is that round's control's to say.
        auto const cs_chunks = CS_MS * 1'000'000 / chunk_ns;
        log::info("inversion.bench: one chunk takes {} ns alone, the critical section is {} "
                  "chunks ({} ms)",
                  chunk_ns, cs_chunks, CS_MS);

        for (usize round = 0; round < rounds; ++round) {
            // What a chunk took in this round's control, which comes first: the
            // host's load, which an emulated CPU's speed follows, is then the
            // same in the unit and in the rounds measured in it.
            u64 unit_ns = 0;
            for (auto const &config: CONFIGS) {
                Sample sample;
                if (!run_round(cpus[0], cpus[1], config, round % PHASES, cs_chunks, unit_ns,
                               sample)) {
                    return 1;
                }
                if (config.mediums == 0) {
                    unit_ns = sample.chunk_ns;
                }
                report(out, round, config, sample);
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(InversionBench, "inversion.bench", ours::inversion_bench,
             "inversion.bench [all] [csv] [rounds=N]: how long a high-priority thread waits for "
             "a Mutex held by a low-priority one while medium-priority threads run");
