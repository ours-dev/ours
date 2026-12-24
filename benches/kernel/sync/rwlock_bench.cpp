/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `rwlock.bench`: what a sync::RwLock costs its waiters, in two parts (docs/perf/261223/
// rwlock-writer-pi.md is the report).
//
// Inversion: a writer of low priority holds the lock while threads of medium priority keep its CPU
// busy, and a thread of high priority asks for it, to read or to write. Where the lock passes no
// priority on, the holder runs at its own weight and the high thread waits for the medium ones too.
// The `boosted` cases start the holder at the high thread's priority: what inheritance would make of
// it, and so the most it could win back. Only the Fair discipline reads a weight.
//
// Load: readers and writers, or writers alone, take and release the lock for a window of time. A hold is long against
// the time a waiter takes to wake, and the pause between two is short against a hold, so that the
// lock is always wanted and what the window shows follows from the order the lock wakes its waiters
// in, with the wake-up latency a small term.
//
// An emulated CPU's speed follows its host's load, which changes within a second. So nothing that a
// figure is checked against is taken from another moment: the inversion part counts who had the CPU
// during the wait itself, and the load part measures the wake-up latency inside the window.
//
//   h wait     inversion: from the high thread asking to holding. Ms.
//   stretch    inversion: the chunks the holder and the medium threads did during that wait, over
//              the holder's own. One is a holder that had the CPU to itself.
//   reads      load: shared holds a second.
//   writes     load: exclusive holds a second.
//   together   load: how many readers were inside at once, at most, between two writers' holds; the
//              mean over the window's holds. What a change of the wake order changes first.
//   r wait     load: the mean and the longest time from asking to holding, for a reader, in us.
//   w wait     the same for a writer.
//   r wake     load: from the last writer's release to the first reader that was waiting for it
//              holding. The mean, in us.
//   w wake     from the last reader's release to the writer that was waiting holding; where there
//              are no readers, from the last writer's release.
//   w release  how long a writer's release() call took, the wake it makes included. The mean, in
//              us. A releaser asks again this long, and a pause, after it let go.
//
// Writers alone do not pause: what is asked there is whether a writer on its way to the lock it was
// woken for can be got ahead of, and a releaser that pauses comes back as that one arrives.
//
//   least      load with two writers or more: the holds of the writer that had fewest, over all
//              writers' holds. Percent. Zero is a writer that never got the lock.
//
// Every metric is a count or a time the scheduler's own decisions make, and no cache or TLB figure,
// so it is printed on an emulator too. That does not make the throughput one a hardware number: an
// emulator does not charge for a cache line that moves between CPUs, which is most of what a
// contended lock costs on a real machine.
//
// The first round of each case is a warm-up: it runs, prints its line and is not in the raw rows.
//
//   rwlock.bench [all] [csv] [rounds=N]
//
// Needs two CPUs for the inversion part and uses every CPU for the load.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/rwlock.hpp>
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
    using TimePoint = decltype(SteadyClock::now());
    using RwLock = lockdep::Lock<sync::RwLock>;

    /// The priorities of inversion.bench, so the two reports read alike: eight levels apart, a
    /// medium thread outweighs the low one 1.225^8 = 5.07 times.
    constexpr usize LOW_PRIORITY = 8;
    constexpr usize MEDIUM_PRIORITY = 16;
    constexpr usize HIGH_PRIORITY = 24;

    constexpr usize MAX_MEDIUM = 2;
    constexpr usize MAX_WORKERS = 8;

    /// Steps of the loop between two counts of it: the unit a critical section is made of.
    constexpr usize CHUNK = 500;
    /// What the low writer's critical section takes on a CPU alone: many slices.
    constexpr usize CS_MS = 100;
    constexpr usize CALIBRATION_MS = 200;

    /// How long each hold of the load part lasts, and the pause between two.
    constexpr auto HOLD = Microseconds(500);
    constexpr auto PAUSE = Microseconds(20);
    constexpr auto WARM_UP = Milliseconds(50);
    constexpr auto WINDOW = Milliseconds(500);

    constexpr auto SETTLE = Milliseconds(100);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr auto HOLD_WITHIN = Seconds(10);
    constexpr auto JOIN_WITHIN = Seconds(60);

    constexpr usize DEFAULT_ROUNDS = 11;
    constexpr usize MAX_ROUNDS = 1000;
    constexpr u64 SEED = 0x9e3779b97f4a7c15ULL;

    constexpr char const *DISCIPLINE = [] {
        if constexpr (SCHED_NORMAL_DISCIPLINE_FAIR) {
            return "fair";
        } else {
            return "rr";
        }
    }();

    /// Where the run's lines go, and whether its raw samples do too.
    struct Output {
        bench::Run const &run;
        bool csv;

        /// One raw sample; |milli| is the value in thousandths. The warm-up, round 0, has none.
        auto sample(usize const round, char const *const config, char const *const metric,
                    char const *const unit, u64 const milli) const -> void {
            if (csv && round != 0) {
                log::info("{}: csv: {},{},{},{}.{:03}", run.name(), config, metric, unit,
                          milli / 1000, milli % 1000);
            }
        }
    };

    auto sleep_for(Duration const duration) -> void {
        // The sleep is not interruptible, so it cannot be cut short.
        auto _ = Thread::Current::sleep_for(duration, task::Interruptible::No);
    }

    /// Spins on the CPU until |duration| has passed.
    auto busy_for(Duration const duration) -> void {
        auto const until = SteadyClock::now() + duration;
        while (SteadyClock::now() < until) {
            arch::spin_hint();
        }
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
        auto _ = thread->resume();
        return thread;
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
            sleep_for(POLL_INTERVAL);
        }

        ~Pinned() {
            Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
        }

        Pinned(Pinned const &) = delete;
        auto operator=(Pinned const &) -> Pinned & = delete;
    };

    /// The unit of work: register-only steps, not inlined and aligned past its own size so that the
    /// loop never straddles a page (see inversion_bench.cpp for why that matters to an emulator).
    [[gnu::noinline, gnu::aligned(256)]]
    auto do_chunk(u64 x) -> u64 {
        for (usize i = 0; i < CHUNK; ++i) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
        }
        return x;
    }

    /// A thread that does chunks until it is told to stop: a medium thread, or the calibrator.
    struct Spinner {
        std::atomic<bool> const *stop = nullptr;
        std::atomic<u64> chunks{0};
        /// Written and never read: it keeps the loop from being optimised away.
        std::atomic<u64> sink{0};
    };

    auto step(Spinner &spinner, u64 const x) -> u64 {
        auto const next = do_chunk(x);
        spinner.sink.store(next, std::memory_order_relaxed);
        spinner.chunks.store(spinner.chunks.load(std::memory_order_relaxed) + 1,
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

    struct Calibrator {
        Calibrator() {
            spinner.stop = &stop;
        }

        std::atomic<bool> stop{false};
        Spinner spinner;
    };

    /// What one chunk takes on |cpu| alone, in nanoseconds; zero if it could not be measured.
    [[nodiscard]]
    auto calibrate(CpuNum const cpu) -> u64 {
        auto *const state = new (mm::ALLOC_KERNEL) Calibrator();
        if (state == nullptr) {
            return 0;
        }
        auto *const thread =
            start_on(cpu, "rwlock.bench/calibrate", spin_routine, &state->spinner, MEDIUM_PRIORITY);
        if (thread == nullptr) {
            delete state;
            return 0;
        }
        sleep_for(SETTLE);
        auto const before = state->spinner.chunks.load(std::memory_order_relaxed);
        auto const started = SteadyClock::now();
        sleep_for(Milliseconds(CALIBRATION_MS));
        auto const chunks = state->spinner.chunks.load(std::memory_order_relaxed) - before;
        auto const elapsed_ns = static_cast<u64>((SteadyClock::now() - started).count());
        state->stop.store(true, std::memory_order_release);
        if (!join_thread(thread) || chunks == 0) {
            return 0;
        }
        delete state;
        return elapsed_ns / chunks;
    }

    // ---- Inversion ----

    struct InversionConfig {
        char const *name;
        /// Whether the high thread asks for the lock exclusively.
        bool is_writer;
        usize mediums;
        usize holder_priority;
    };

    constexpr InversionConfig INVERSION_CONFIGS[] = {
        {"read-alone", false, 0, LOW_PRIORITY},
        {"read-1-medium", false, 1, LOW_PRIORITY},
        {"read-2-medium", false, 2, LOW_PRIORITY},
        {"read-2-medium-boosted", false, 2, HIGH_PRIORITY},
        {"write-alone", true, 0, LOW_PRIORITY},
        {"write-1-medium", true, 1, LOW_PRIORITY},
        {"write-2-medium", true, 2, LOW_PRIORITY},
        {"write-2-medium-boosted", true, 2, HIGH_PRIORITY},
    };

    /// One round's state, freed only once every thread of it is joined.
    struct Inversion {
        Inversion(u64 const chunks, bool const writes) : cs_chunks(chunks), is_writer(writes) {
            for (auto &medium: mediums) {
                medium.stop = &stop;
            }
        }

        RwLock lock{lockdep::lock_class<struct RwLockBenchLock>()};
        u64 const cs_chunks;
        bool const is_writer;
        std::atomic<bool> stop{false};
        std::atomic<bool> low_holds{false};
        Spinner mediums[MAX_MEDIUM];
        Spinner low;
        /// Written by the high thread before it is joined, read after.
        u64 h_wait_ns = 0;
        u64 low_chunks = 0;
        u64 medium_chunks = 0;

        /// The chunks the medium threads have done so far.
        [[nodiscard]]
        auto mediums_done() const -> u64 {
            u64 sum = 0;
            for (auto const &medium: mediums) {
                sum += medium.chunks.load(std::memory_order_relaxed);
            }
            return sum;
        }
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto low_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Inversion *>(arg);
        round.lock.lock().acquire();
        round.low_holds.store(true, std::memory_order_release);
        auto x = SEED;
        for (u64 done = 0; done < round.cs_chunks; ++done) {
            x = step(round.low, x);
        }
        round.lock.lock().release();
        return 0;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto high_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Inversion *>(arg);
        auto &lock = round.lock.lock();
        auto const low_before = round.low.chunks.load(std::memory_order_relaxed);
        auto const medium_before = round.mediums_done();
        auto const asked = SteadyClock::now();
        if (round.is_writer) {
            lock.acquire();
        } else {
            lock.acquire_shared();
        }
        round.h_wait_ns = static_cast<u64>((SteadyClock::now() - asked).count());
        round.low_chunks = round.low.chunks.load(std::memory_order_relaxed) - low_before;
        round.medium_chunks = round.mediums_done() - medium_before;
        if (round.is_writer) {
            lock.release();
        } else {
            lock.release_shared();
        }
        return 0;
    }

    /// What one round of the inversion part saw.
    struct Waited {
        u64 ns = 0;
        /// Thousandths; zero where the holder had nothing left to do when asked.
        u64 stretch_milli = 0;
    };

    /// False if the round could not be run; |out| is then not a sample.
    [[nodiscard]]
    auto run_inversion(CpuNum const worker_cpu, InversionConfig const &config, u64 const cs_chunks,
                       Waited &out) -> bool {
        auto *const round = new (mm::ALLOC_KERNEL) Inversion(cs_chunks, config.is_writer);
        if (round == nullptr) {
            return false;
        }

        Thread *mediums[MAX_MEDIUM]{};
        Thread *low = nullptr;
        Thread *high = nullptr;
        auto ok = true;
        for (usize i = 0; i < config.mediums && ok; ++i) {
            mediums[i] = start_on(worker_cpu, "rwlock.bench/medium", spin_routine,
                                  &round->mediums[i], MEDIUM_PRIORITY);
            ok = mediums[i] != nullptr;
        }
        if (ok) {
            sleep_for(SETTLE);
            low = start_on(worker_cpu, "rwlock.bench/low", low_routine, round,
                           config.holder_priority);
            ok = low != nullptr;
        }
        auto const give_up = SteadyClock::now() + HOLD_WITHIN;
        while (ok && !round->low_holds.load(std::memory_order_acquire)) {
            ok = SteadyClock::now() < give_up;
            sleep_for(POLL_INTERVAL);
        }
        if (ok) {
            high = start_on(worker_cpu, "rwlock.bench/high", high_routine, round, HIGH_PRIORITY);
            ok = high != nullptr;
        }

        auto joined = true;
        if (high != nullptr) {
            joined = join_thread(high) && joined;
        }
        if (low != nullptr) {
            joined = join_thread(low) && joined;
        }
        round->stop.store(true, std::memory_order_release);
        for (auto *const medium: mediums) {
            if (medium != nullptr) {
                joined = join_thread(medium) && joined;
            }
        }
        if (!joined) {
            // Leaked: a thread may still read it.
            return false;
        }
        out.ns = round->h_wait_ns;
        if (round->low_chunks != 0) {
            out.stretch_milli =
                (round->low_chunks + round->medium_chunks) * 1000 / round->low_chunks;
        }
        delete round;
        return ok;
    }

    // ---- Load ----

    struct LoadConfig {
        char const *name;
        usize readers;
        usize writers;
        /// Between a thread's release and its next request.
        Duration pause = PAUSE;
    };

    constexpr LoadConfig LOAD_CONFIGS[] = {
        {"3r-1w", 3, 1},
        {"2r-2w", 2, 2},
        {"6r-2w", 6, 2},
        {"0r-2w", 0, 2, Duration{}},
    };

    /// What one side of the load did in the window.
    struct Side {
        std::atomic<u64> holds{0};
        std::atomic<u64> waited_ns{0};
        std::atomic<u64> longest_ns{0};

        auto note(u64 const ns) -> void {
            holds.fetch_add(1, std::memory_order_relaxed);
            waited_ns.fetch_add(ns, std::memory_order_relaxed);
            auto longest = longest_ns.load(std::memory_order_relaxed);
            while (ns > longest &&
                   !longest_ns.compare_exchange_weak(longest, ns, std::memory_order_relaxed)) {
            }
        }
    };

    struct Load;

    /// One writer of the load: what it runs on, and how often it got the lock.
    struct Writer {
        Load *load = nullptr;
        std::atomic<u64> holds{0};
    };

    struct Load {
        Load(bool const readers, Duration const between) : has_readers(readers), pause(between) {
            for (auto &writer: writers_by_thread) {
                writer.load = this;
            }
        }

        bool const has_readers;
        Duration const pause;
        Writer writers_by_thread[MAX_WORKERS];

        RwLock lock{lockdep::lock_class<struct RwLockBenchLoadLock>()};
        /// Set once the warm-up is over: what happens before is not counted.
        std::atomic<bool> counting{false};
        std::atomic<bool> stop{false};
        Side reads;
        Side writes;
        std::atomic<u64> inside{0};
        /// The most readers inside at once since the last writer's hold.
        std::atomic<u64> peak{0};
        std::atomic<u64> peaks_summed{0};

        /// When the last release of either side began, in ns since |epoch|; zero once a waiter has
        /// taken it, so that one release is measured once.
        std::atomic<i64> writer_released{0};
        std::atomic<i64> reader_released{0};
        Side reader_wakes;
        Side writer_wakes;
        Side writer_releases;
        TimePoint const epoch = SteadyClock::now();

        [[nodiscard]]
        auto elapsed_ns() const -> i64 {
            return (SteadyClock::now() - epoch).count();
        }

        /// The release a waiting writer is woken by.
        [[nodiscard]]
        auto release_a_writer_waits_for() -> std::atomic<i64> & {
            if (has_readers) {
                return reader_released;
            }
            return writer_released;
        }

        /// Called by a thread that asked at |asked| and holds since |got|: notes in |wakes| how
        /// long it took to wake, if it is the first to hold after |released| and was waiting then.
        auto note_wake(std::atomic<i64> &released, Side &wakes, i64 const asked, i64 const got)
            -> void {
            auto const at = released.exchange(0, std::memory_order_relaxed);
            if (at > asked && counting.load(std::memory_order_relaxed)) {
                wakes.note(static_cast<u64>(got - at));
            }
        }
    };

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto reader_routine(void *const arg) -> i32 {
        auto &load = *static_cast<Load *>(arg);
        auto &lock = load.lock.lock();
        while (!load.stop.load(std::memory_order_acquire)) {
            auto const asked = load.elapsed_ns();
            lock.acquire_shared();
            auto const got = load.elapsed_ns();
            auto const waited = static_cast<u64>(got - asked);
            load.note_wake(load.writer_released, load.reader_wakes, asked, got);

            auto const inside = load.inside.fetch_add(1, std::memory_order_relaxed) + 1;
            auto peak = load.peak.load(std::memory_order_relaxed);
            while (inside > peak &&
                   !load.peak.compare_exchange_weak(peak, inside, std::memory_order_relaxed)) {
            }
            busy_for(HOLD);
            load.inside.fetch_sub(1, std::memory_order_relaxed);
            load.reader_released.store(load.elapsed_ns(), std::memory_order_relaxed);
            lock.release_shared();

            if (load.counting.load(std::memory_order_relaxed)) {
                load.reads.note(waited);
            }
            busy_for(load.pause);
        }
        return 0;
    }

    TA_NO_THREAD_SAFETY_ANALYSIS
    auto writer_routine(void *const arg) -> i32 {
        auto &writer = *static_cast<Writer *>(arg);
        auto &load = *writer.load;
        auto &lock = load.lock.lock();
        while (!load.stop.load(std::memory_order_acquire)) {
            auto const asked = load.elapsed_ns();
            lock.acquire();
            auto const got = load.elapsed_ns();
            auto const waited = static_cast<u64>(got - asked);
            load.note_wake(load.release_a_writer_waits_for(), load.writer_wakes, asked, got);

            auto const peak = load.peak.exchange(0, std::memory_order_relaxed);
            busy_for(HOLD);
            auto const releasing = load.elapsed_ns();
            load.writer_released.store(releasing, std::memory_order_relaxed);
            lock.release();
            if (load.counting.load(std::memory_order_relaxed)) {
                load.writer_releases.note(static_cast<u64>(load.elapsed_ns() - releasing));
            }

            if (load.counting.load(std::memory_order_relaxed)) {
                writer.holds.fetch_add(1, std::memory_order_relaxed);
                load.writes.note(waited);
                load.peaks_summed.fetch_add(peak, std::memory_order_relaxed);
            }
            busy_for(load.pause);
        }
        return 0;
    }

    /// One window of |config|, its threads spread over the CPUs, and its samples.
    [[nodiscard]]
    auto run_load(Output const &out, usize const round, LoadConfig const &config) -> bool {
        auto *const load = new (mm::ALLOC_KERNEL) Load(config.readers != 0, config.pause);
        if (load == nullptr) {
            return false;
        }

        Thread *threads[MAX_WORKERS]{};
        auto const count = config.readers + config.writers;
        auto const num_cpus = Cpu::num_online_cpus();
        auto ok = true;
        for (usize i = 0; i < count && ok; ++i) {
            // Writers first, so that the mix is on the low CPUs whatever their number.
            auto const routine = i < config.writers ? writer_routine : reader_routine;
            void *arg = load;
            if (i < config.writers) {
                arg = &load->writers_by_thread[i];
            }
            threads[i] = start_on(static_cast<CpuNum>(i % num_cpus), "rwlock.bench/load", routine,
                                  arg, MEDIUM_PRIORITY);
            ok = threads[i] != nullptr;
        }
        u64 elapsed_ns = 0;
        if (ok) {
            sleep_for(WARM_UP);
            load->counting.store(true, std::memory_order_relaxed);
            auto const started = SteadyClock::now();
            sleep_for(WINDOW);
            load->counting.store(false, std::memory_order_relaxed);
            elapsed_ns = static_cast<u64>((SteadyClock::now() - started).count());
        }
        load->stop.store(true, std::memory_order_release);
        for (auto *const thread: threads) {
            if (thread != nullptr && !join_thread(thread)) {
                log::error("rwlock.bench: {}: a thread did not join", config.name);
                return false;
            }
        }

        auto const reads = load->reads.holds.load(std::memory_order_relaxed);
        auto const writes = load->writes.holds.load(std::memory_order_relaxed);
        if (!ok || writes == 0 || (config.readers != 0 && reads == 0)) {
            log::error("rwlock.bench: {}: {} reads and {} writes, not a sample", config.name, reads,
                       writes);
            delete load;
            return false;
        }

        // All in thousandths of the unit the row names.
        auto const per_second = [elapsed_ns](u64 const holds) {
            return holds * 1'000'000'000 / (elapsed_ns / 1000);
        };
        auto const mean_of = [](Side const &side) -> u64 {
            auto const count = side.holds.load(std::memory_order_relaxed);
            if (count == 0) {
                return 0;
            }
            return side.waited_ns.load(std::memory_order_relaxed) / count;
        };
        auto const r_mean = mean_of(load->reads);
        auto const w_mean = mean_of(load->writes);
        auto const r_longest = load->reads.longest_ns.load(std::memory_order_relaxed);
        auto const w_longest = load->writes.longest_ns.load(std::memory_order_relaxed);
        auto const r_wake = mean_of(load->reader_wakes);
        auto const w_wake = mean_of(load->writer_wakes);
        auto const w_release = mean_of(load->writer_releases);
        auto const together = load->peaks_summed.load(std::memory_order_relaxed) * 1000 / writes;
        auto fewest = writes;
        for (usize i = 0; i < config.writers; ++i) {
            auto const holds = load->writers_by_thread[i].holds.load(std::memory_order_relaxed);
            if (holds < fewest) {
                fewest = holds;
            }
        }
        auto const least = fewest * 100'000 / writes;
        delete load;

        log::info("rwlock.bench: round {} {}: {} reads/s, {} writes/s, together {}.{:03}, r wait "
                  "{} us mean {} us longest, w wait {} us mean {} us longest, least {}.{:03}%",
                  round, config.name, per_second(reads) / 1000, per_second(writes) / 1000,
                  together / 1000, together % 1000, r_mean / 1000, r_longest / 1000, w_mean / 1000,
                  w_longest / 1000, least / 1000, least % 1000);
        out.sample(round, config.name, "writes", "1/s", per_second(writes));
        out.sample(round, config.name, "w wait mean", "us", w_mean);
        out.sample(round, config.name, "w wait longest", "us", w_longest);
        out.sample(round, config.name, "w release", "us", w_release);
        if (config.writers > 1) {
            out.sample(round, config.name, "least", "%", least);
        }
        // Nothing wakes a writer that is never made to wait, or never gets the lock.
        if (w_wake != 0) {
            out.sample(round, config.name, "w wake", "us", w_wake);
        }
        if (config.readers == 0) {
            return true;
        }
        if (r_wake == 0 || w_wake == 0) {
            log::error("rwlock.bench: {}: nobody was waiting at a release", config.name);
            return false;
        }
        out.sample(round, config.name, "reads", "1/s", per_second(reads));
        out.sample(round, config.name, "together", "readers", together);
        out.sample(round, config.name, "r wait mean", "us", r_mean);
        out.sample(round, config.name, "r wait longest", "us", r_longest);
        out.sample(round, config.name, "r wake", "us", r_wake);
        return true;
    }

    auto rwlock_bench(gktl::Invocation const &invocation) -> int {
        auto options = gktl::Options{"rwlock.bench"};
        options.add<bool>("all").help("run the hardware-only metrics on an emulator too");
        options.add<bool>("csv").help("print the samples as CSV rows too");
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
            log::error("rwlock.bench: rounds takes a number from 1 to {}", MAX_ROUNDS);
            gktl::print_usage(options);
            return 1;
        }
        auto const run = bench::Run("rwlock.bench", values.get<bool>("all"));
        auto const out = Output{.run = run, .csv = values.get<bool>("csv")};

        CpuNum cpus[2];
        usize found = 0;
        Cpu::online_mask().for_each([&cpus, &found](CpuNum const cpu) {
            if (found < 2) {
                cpus[found++] = cpu;
            }
        });
        if (found < 2) {
            log::info("rwlock.bench: skip  needs 2 online CPUs, {} are", found);
            return run.finish();
        }
        log::info("rwlock.bench: discipline: {}, priorities low {} medium {} high {}", DISCIPLINE,
                  LOW_PRIORITY, MEDIUM_PRIORITY, HIGH_PRIORITY);

        {
            Pinned const pinned{cpus[0]};
            auto const chunk_ns = calibrate(cpus[1]);
            if (chunk_ns == 0) {
                log::error("rwlock.bench: the calibration thread did not run");
                return 1;
            }
            auto const cs_chunks = CS_MS * 1'000'000 / chunk_ns;
            log::info("rwlock.bench: one chunk takes {} ns alone, the critical section is {} "
                      "chunks ({} ms)",
                      chunk_ns, cs_chunks, CS_MS);

            for (usize round = 0; round < rounds; ++round) {
                for (auto const &config: INVERSION_CONFIGS) {
                    Waited waited;
                    if (!run_inversion(cpus[1], config, cs_chunks, waited)) {
                        log::error("rwlock.bench: {}: the round did not run", config.name);
                        return 1;
                    }
                    auto const h_wait_us = waited.ns / 1000;
                    log::info("rwlock.bench: round {} {}: h wait {}.{:03} ms, stretch {}.{:03}",
                              round, config.name, h_wait_us / 1000, h_wait_us % 1000,
                              waited.stretch_milli / 1000, waited.stretch_milli % 1000);
                    out.sample(round, config.name, "h wait", "ms", h_wait_us);
                    if (config.mediums != 0) {
                        out.sample(round, config.name, "stretch", "x", waited.stretch_milli);
                    }
                }
            }
        }

        for (usize round = 0; round < rounds; ++round) {
            for (auto const &config: LOAD_CONFIGS) {
                if (!run_load(out, round, config)) {
                    return 1;
                }
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(RwLockBench, "rwlock.bench", ours::rwlock_bench,
             "rwlock.bench [all] [csv] [rounds=N]: what a RwLock's waiters wait, with a "
             "low-priority writer under load and with readers and writers in a loop");
