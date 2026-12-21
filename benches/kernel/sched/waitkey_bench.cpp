/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `waitkey.bench`: what the order a wait queue wakes its waiters in is worth, and costs. The order
// is the order of the waiters' keys, and a key follows a waiter's weight, so a waiter that comes
// late and weighs much passes one that came early and weighs little (docs/perf/261218/wait-queue-key.md
// is the report). Three kinds of case, each with `k` waiters and a critical section of `c`:
//
// key: the work the key adds to every park, alone: the clock read that stamps the waiter's arrival
//   and the division that turns the scheduling period into a virtual time at the waiter's weight.
//   A queue that ordered by something already stored did neither.
//
//   clock read   one read of the clock. Ns.
//   key          one read of the clock and the key's arithmetic on it. Ns.
//
// typical: a few threads take one Mutex in turn, each holding it for `c`, and every release hands
//   it to the thread at the head of the queue. With two threads the waiter finds an empty queue
//   (k = 0), with three one other waiter is ahead of it (k = 1). Nothing can pass anything here,
//   so what is measured is what the key costs the hand-off.
//
//   hand-off   the time one hand-off takes beyond the section: the total time over the number of
//              hand-offs, less `c`. The spin that makes the section is in it. Us.
//
// best: a high thread waits for a lock whose holder waits for a gate behind `k` threads, each
//   holding the gate for `c`. Priority inheritance gives the holder the high thread's weight; the
//   key decides whether it is woken ahead of the `k`.
//
//   1. a gate thread takes the gate Mutex and holds it;
//   2. `k` threads ask for the gate one after another and wait: they are ahead in its queue;
//   3. the holder takes the lock Mutex, then asks for the gate and waits behind them;
//   4. the high thread asks for the lock Mutex and waits for the holder;
//   5. the gate thread lets go of the gate. A waiter at the head of the queue gets it. If that is
//      the holder, it takes the gate, lets go of the lock and the high thread has it; if it is one
//      of the `k`, that one holds the gate for `c` first, and so does each after it.
//
//   h wait           from the high thread asking for the lock to holding it. Ms.
//   h after release  from the gate being let go to the high thread holding the lock. Ms. With no
//                    key that moves the holder ahead it is `k` times `c` and a little more.
//   threads before   how many of the `k` threads took the gate before the holder did: the order of
//                    the queue itself, with no time in it.
//
// worst: the other side of the same key. A light thread asks for the gate and waits; then `k`
//   heavy threads, eight levels above it, ask after it. The key lets each of them pass the light
//   thread, which waits for all `k` sections.
//
//   light wait           from the light thread asking for the gate to holding it. Ms.
//   light after release  from the gate being let go to the light thread holding it. Ms.
//   threads before       how many heavy threads took the gate before the light thread did.
//   window               from the light thread asking to the last heavy thread asking: how long
//                        after the light thread the heavy ones came. Ms.
//
// Every thread but the controller is on one CPU, so nothing runs while another waits for the CPU:
// what is measured is the order of the queue and what a hand-off costs. Each time is one a
// scheduler's own decisions make, and none needs a cache or a TLB, so `bench::Run` marks them
// `AnyMachine`.
//
// Each round allocates its state and joins every thread. The first round is a warm-up: it runs,
// prints its lines and is not in the raw rows.
//
//   waitkey.bench [all] [csv] [rounds=N]
//
// `csv` also prints every raw sample, one line each, as `waitkey.bench: csv:
// case,metric,unit,value` (docs/perf/TEMPLATE.md). `rounds` is the number of rounds including the
// warm-up, eleven if not given.
//
// Needs two CPUs: the controller's and the workers'.
#include <ours/chrono.hpp>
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
    using task::priority_to_weight;
    using task::scheduling_period;
    using task::Thread;
    using task::to_sched_time;
    using task::to_virtual_time;
    using time::SteadyClock;

    /// Every thread but the high one and the heavy ones is of the default priority. Those are
    /// eight levels above: each weighs about five times as much as one of the others.
    constexpr usize NORMAL_PRIORITY = task::DEFAULT_PRIORITY;
    constexpr usize HIGH_PRIORITY = task::DEFAULT_PRIORITY + 8;
    static_assert(HIGH_PRIORITY <= task::HIGHEST_PRIORITY);

    /// The most threads a case puts in a queue, `k` or a few more, and the most threads of a round:
    /// those and the gate, the holder and the high thread, or the light thread.
    constexpr usize MAX_WAITERS = 16;
    constexpr usize MAX_THREADS = MAX_WAITERS + 3;

    /// How many times the key case computes the key.
    constexpr usize KEY_CALLS = 20000;

    /// How many hand-offs each thread of a typical case makes.
    constexpr usize ITERATIONS = 500;

    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// A thread has to be given the CPU, and to park.
    constexpr auto PARK_WITHIN = Seconds(10);
    constexpr auto JOIN_WITHIN = Seconds(60);

    constexpr usize DEFAULT_ROUNDS = 11;
    constexpr usize MAX_ROUNDS = 1000;

    enum class Kind : u8 {
        Key,
        Typical,
        Best,
        Worst,
    };

    /// One thing a case measures. The unit is the one the report names, and a sample is kept in
    /// thousandths of it.
    struct Metric {
        char const *name;
        char const *unit;
    };

    constexpr Metric KEY_METRICS[] = {
        {.name = "clock read", .unit = "ns"},
        {.name = "key", .unit = "ns"},
    };
    constexpr Metric TYPICAL_METRICS[] = {{.name = "hand-off", .unit = "us"}};
    constexpr Metric BEST_METRICS[] = {
        {.name = "h wait", .unit = "ms"},
        {.name = "h after release", .unit = "ms"},
        {.name = "threads before", .unit = "threads"},
    };
    constexpr Metric WORST_METRICS[] = {
        {.name = "light wait", .unit = "ms"},
        {.name = "light after release", .unit = "ms"},
        {.name = "threads before", .unit = "threads"},
        {.name = "window", .unit = "ms"},
    };
    constexpr usize MAX_METRICS = 4;

    /// One case: |waiters| is `k`, how many threads are in the queue ahead of the one measured,
    /// and |section_us| is `c`, how long each holds the Mutex.
    struct Config {
        Kind kind;
        usize waiters;
        i64 section_us;
        char const *name;
    };

    constexpr Config CONFIGS[] = {
        {.kind = Kind::Key, .waiters = 0, .section_us = 0, .name = "key-cost"},
        {.kind = Kind::Typical, .waiters = 0, .section_us = 100, .name = "typical-k0-c100us"},
        {.kind = Kind::Typical, .waiters = 1, .section_us = 100, .name = "typical-k1-c100us"},
        {.kind = Kind::Best, .waiters = 0, .section_us = 100, .name = "best-k0"},
        {.kind = Kind::Best, .waiters = 4, .section_us = 100, .name = "best-k4-c100us"},
        {.kind = Kind::Best, .waiters = 4, .section_us = 1000, .name = "best-k4-c1ms"},
        {.kind = Kind::Best, .waiters = 4, .section_us = 10000, .name = "best-k4-c10ms"},
        {.kind = Kind::Best, .waiters = 16, .section_us = 100, .name = "best-k16-c100us"},
        {.kind = Kind::Best, .waiters = 16, .section_us = 1000, .name = "best-k16-c1ms"},
        {.kind = Kind::Best, .waiters = 16, .section_us = 10000, .name = "best-k16-c10ms"},
        {.kind = Kind::Worst, .waiters = 16, .section_us = 100, .name = "worst-k16-c100us"},
        {.kind = Kind::Worst, .waiters = 16, .section_us = 10000, .name = "worst-k16-c10ms"},
    };

    constexpr auto metrics_of(Kind const kind) -> std::pair<Metric const *, usize> {
        switch (kind) {
            case Kind::Key:
                return {KEY_METRICS, std::size(KEY_METRICS)};
            case Kind::Typical:
                return {TYPICAL_METRICS, std::size(TYPICAL_METRICS)};
            case Kind::Best:
                return {BEST_METRICS, std::size(BEST_METRICS)};
            case Kind::Worst:
                return {WORST_METRICS, std::size(WORST_METRICS)};
        }
        return {nullptr, 0};
    }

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

        explicit Round(Duration const section_in) : section(section_in) {}

        /// Nanoseconds since the round was made, which is what every time stamp below is.
        [[nodiscard]]
        auto elapsed_ns() const -> i64 {
            return (SteadyClock::now() - epoch).count();
        }

        /// `c`: how long each thread holds the Mutex it asked for.
        Duration const section;
        sync::Mutex gate;
        sync::Mutex lock;
        TimePoint const epoch = SteadyClock::now();

        /// Set by the gate thread once it holds the gate.
        std::atomic<bool> gate_held{false};
        /// Set by the controller: the gate may be let go, and the threads of a typical case may
        /// start. Set whatever came of the set-up, so that every thread ends.
        std::atomic<bool> go{false};

        /// Typical: which slot each thread takes to note when it is done, and how many hand-offs
        /// each makes.
        std::atomic<usize> next_slot{0};
        usize iterations = 0;
        i64 done_ns[MAX_THREADS]{};

        /// Worst: when the heavy thread that asked last did. Each heavy thread is parked before
        /// the next starts, so the one that stored last is the one that asked last.
        std::atomic<i64> last_heavy_asked_ns{0};

        /// How many threads have taken the gate, counted by each as it does, so the number a
        /// thread reads is how many took it before. Each is read by the controller once joined.
        std::atomic<usize> gate_turns{0};
        usize turns_before_measured = 0;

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
        while (!round.go.load(std::memory_order_acquire)) {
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
        round.gate_turns.fetch_add(1, std::memory_order_relaxed);
        spin_for(round.section);
        round.gate.release();
        return 0;
    }

    /// Takes the lock, then waits for the gate behind the threads ahead, and on getting it lets
    /// the lock go first: the high thread is made runnable before anything else can wake.
    auto holder_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        round.lock.acquire();
        round.gate.acquire();
        round.turns_before_measured = round.gate_turns.fetch_add(1, std::memory_order_relaxed);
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

    /// The light thread of a worst case: notes the time it asks for the gate and the time it has
    /// it, holds it for a section.
    auto light_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        round.asked_ns = round.elapsed_ns();
        round.gate.acquire();
        round.acquired_ns = round.elapsed_ns();
        round.turns_before_measured = round.gate_turns.fetch_add(1, std::memory_order_relaxed);
        spin_for(round.section);
        round.gate.release();
        return 0;
    }

    /// A heavy thread of a worst case: notes the time it asks for the gate, holds it for a
    /// section.
    auto heavy_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        round.last_heavy_asked_ns.store(round.elapsed_ns(), std::memory_order_relaxed);
        round.gate.acquire();
        round.gate_turns.fetch_add(1, std::memory_order_relaxed);
        spin_for(round.section);
        round.gate.release();
        return 0;
    }

    /// What every thread of a typical case does: takes the gate, holds it for a section and lets
    /// it go, |count| times. Every release hands the gate to the thread at the head of the queue,
    /// so the next time this thread asks for it, it waits.
    ///
    /// The thread gives up the CPU once while it holds the gate. The threads share one CPU, and
    /// one that is woken by a release may run at once or only when the releaser stops: if it runs
    /// at once the releaser has not asked again yet, and without the yield the woken thread would
    /// take, hold and let go of the gate with nobody waiting, over and over, until the releaser
    /// next ran. With it, whoever runs next asks for the gate while its holder is still in the
    /// section, and waits. The yield costs the same in every build, and is part of the figure.
    auto churn(Round &round, usize const count) -> void {
        for (usize i = 0; i < count; ++i) {
            round.gate.acquire();
            spin_for(round.section);
            Thread::Current::yield();
            round.gate.release();
        }
        auto const slot = round.next_slot.fetch_add(1, std::memory_order_relaxed);
        round.done_ns[slot] = round.elapsed_ns();
    }

    /// The first thread of a typical case: takes the gate and holds it until the controller says,
    /// by which time the others are waiting for it. Without that the threads, which share one CPU,
    /// would run one after another, each taking a Mutex nobody waits for, and no hand-off would be
    /// made.
    auto churn_first_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        round.gate.acquire();
        round.gate_held.store(true, std::memory_order_release);
        while (!round.go.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        spin_for(round.section);
        round.gate.release();
        churn(round, round.iterations - 1);
        return 0;
    }

    /// The other threads of a typical case: wait for the gate, then churn.
    auto churn_routine(void *const arg) -> i32 {
        auto &round = *static_cast<Round *>(arg);
        churn(round, round.iterations);
        return 0;
    }

    [[nodiscard]]
    auto join_thread(Thread *const thread) -> bool {
        return thread->join(nullptr, time::Deadline::at(SteadyClock::now() + JOIN_WITHIN)) ==
               Status::Ok;
    }

    /// The threads of one round, kept so that every one of them is joined before the round's state
    /// goes.
    class Crew {
      public:
        explicit Crew(CpuNum const cpu) : m_cpu(cpu) {}

        /// Starts a thread allowed on the crew's CPU alone. Null if it could not be made.
        [[nodiscard]]
        auto start(char const *const name, Thread::StartRoutine const entry, void *const arg,
                   usize const priority) -> Thread * {
            if (m_count == MAX_THREADS) {
                return nullptr;
            }
            auto *const thread = Thread::spawn(name, entry, arg, priority);
            if (thread == nullptr) {
                return nullptr;
            }
            thread->set_cpu_affinity_hard(CpuMask::of(m_cpu));
            // The thread is new, so it cannot already be running: resume() only says whether it
            // was.
            auto _ = thread->resume();
            m_threads[m_count] = thread;
            m_names[m_count] = name;
            ++m_count;
            return thread;
        }

        /// Joins every thread started. False if one did not join: it may still read the round's
        /// state, and there is nothing more to do about it here.
        [[nodiscard]]
        auto join_all() -> bool {
            auto joined = true;
            for (usize i = 0; i < m_count; ++i) {
                if (!join_thread(m_threads[i])) {
                    log::error("waitkey.bench: the {} thread did not join", m_names[i]);
                    joined = false;
                }
            }
            m_count = 0;
            return joined;
        }

      private:
        CpuNum m_cpu;
        Thread *m_threads[MAX_THREADS]{};
        char const *m_names[MAX_THREADS]{};
        usize m_count = 0;
    };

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

    /// Starts a thread and waits for it to park.
    [[nodiscard]]
    auto start_and_park(Crew &crew, char const *const name, Thread::StartRoutine const entry,
                        Round *const round, usize const priority) -> bool {
        auto *const thread = crew.start(name, entry, round, priority);
        return thread != nullptr && wait_for([thread] { return thread->is_state_parked(); });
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

    /// What one round saw, each in thousandths of its metric's unit, in the order its kind lists
    /// the metrics.
    struct Sample {
        u64 value[MAX_METRICS]{};
    };

    /// Makes a round's state, which is freed with `delete`. Null if the heap is out.
    [[nodiscard]]
    auto make_round(Config const &config) -> Round * {
        return new (mm::ALLOC_KERNEL) Round(Duration(Microseconds(config.section_us)));
    }

    /// Lets the gate go, whatever came of the set-up, so that the threads waiting for it end, and
    /// joins them all. False if one did not join: the round's state is then left to it and must
    /// not be freed.
    [[nodiscard]]
    auto wind_down(Round &round, Crew &crew) -> bool {
        round.go.store(true, std::memory_order_release);
        return crew.join_all();
    }

    /// A time in nanoseconds as a sample in thousandths of a microsecond, which is the same
    /// number, and one in thousandths of a millisecond.
    [[nodiscard]]
    auto ns_to_thousandths_of_us(i64 const ns) -> u64 {
        return static_cast<u64>(ns);
    }

    [[nodiscard]]
    auto ns_to_thousandths_of_ms(i64 const ns) -> u64 {
        return static_cast<u64>(ns) / 1000;
    }

    /// A best case: |config.waiters| threads ahead of the holder. False if it could not be set
    /// up or a thread did not join; |out| is then not a sample.
    [[nodiscard]]
    auto run_best_round(CpuNum const worker_cpu, Config const &config, Sample &out) -> bool {
        auto *const round = make_round(config);
        if (round == nullptr) {
            return false;
        }

        Crew crew{worker_cpu};
        auto *const gate = crew.start("waitkey.bench/gate", gate_routine, round, NORMAL_PRIORITY);
        auto ok = gate != nullptr &&
                  wait_for([round] { return round->gate_held.load(std::memory_order_acquire); });
        for (usize i = 0; i < config.waiters && ok; ++i) {
            ok = start_and_park(crew, "waitkey.bench/ahead", ahead_routine, round, NORMAL_PRIORITY);
        }
        if (ok) {
            ok = start_and_park(crew, "waitkey.bench/holder", holder_routine, round,
                                NORMAL_PRIORITY);
        }
        if (ok) {
            ok = start_and_park(crew, "waitkey.bench/high", high_routine, round, HIGH_PRIORITY);
        }

        if (!wind_down(*round, crew)) {
            return false;
        }
        if (!ok) {
            log::error("waitkey.bench: the round did not get going");
            delete round;
            return false;
        }

        auto const h_wait_ns = round->acquired_ns - round->asked_ns;
        auto const after_release_ns = round->acquired_ns - round->released_ns;
        auto const turns_before = static_cast<u64>(round->turns_before_measured);
        delete round;
        if (h_wait_ns < 0 || after_release_ns < 0) {
            log::error("waitkey.bench: the time stamps are out of order");
            return false;
        }

        out.value[0] = ns_to_thousandths_of_ms(h_wait_ns);
        out.value[1] = ns_to_thousandths_of_ms(after_release_ns);
        out.value[2] = turns_before * 1000;
        return true;
    }

    /// A worst case: the light thread asks for the gate, then |config.waiters| heavy threads do.
    [[nodiscard]]
    auto run_worst_round(CpuNum const worker_cpu, Config const &config, Sample &out) -> bool {
        auto *const round = make_round(config);
        if (round == nullptr) {
            return false;
        }

        Crew crew{worker_cpu};
        auto *const gate = crew.start("waitkey.bench/gate", gate_routine, round, NORMAL_PRIORITY);
        auto ok = gate != nullptr &&
                  wait_for([round] { return round->gate_held.load(std::memory_order_acquire); });
        if (ok) {
            ok = start_and_park(crew, "waitkey.bench/light", light_routine, round, NORMAL_PRIORITY);
        }
        for (usize i = 0; i < config.waiters && ok; ++i) {
            ok = start_and_park(crew, "waitkey.bench/heavy", heavy_routine, round, HIGH_PRIORITY);
        }

        if (!wind_down(*round, crew)) {
            return false;
        }
        if (!ok) {
            log::error("waitkey.bench: the round did not get going");
            delete round;
            return false;
        }

        auto const wait_ns = round->acquired_ns - round->asked_ns;
        auto const after_release_ns = round->acquired_ns - round->released_ns;
        auto const window_ns =
            round->last_heavy_asked_ns.load(std::memory_order_relaxed) - round->asked_ns;
        auto const turns_before = static_cast<u64>(round->turns_before_measured);
        delete round;
        if (wait_ns < 0 || after_release_ns < 0 || window_ns < 0) {
            log::error("waitkey.bench: the time stamps are out of order");
            return false;
        }

        out.value[0] = ns_to_thousandths_of_ms(wait_ns);
        out.value[1] = ns_to_thousandths_of_ms(after_release_ns);
        out.value[2] = turns_before * 1000;
        out.value[3] = ns_to_thousandths_of_ms(window_ns);
        return true;
    }

    /// A typical case: |config.waiters| + 2 threads take the gate in turn.
    [[nodiscard]]
    auto run_typical_round(CpuNum const worker_cpu, Config const &config, Sample &out) -> bool {
        auto *const round = make_round(config);
        if (round == nullptr) {
            return false;
        }
        round->iterations = ITERATIONS;
        auto const threads = config.waiters + 2;

        Crew crew{worker_cpu};
        auto *const first =
            crew.start("waitkey.bench/churn-first", churn_first_routine, round, NORMAL_PRIORITY);
        auto ok = first != nullptr &&
                  wait_for([round] { return round->gate_held.load(std::memory_order_acquire); });
        for (usize i = 1; i < threads && ok; ++i) {
            ok = start_and_park(crew, "waitkey.bench/churn", churn_routine, round, NORMAL_PRIORITY);
        }
        auto const start_ns = round->elapsed_ns();

        if (!wind_down(*round, crew)) {
            return false;
        }
        if (!ok) {
            log::error("waitkey.bench: the round did not get going");
            delete round;
            return false;
        }

        i64 end_ns = 0;
        for (usize i = 0; i < threads; ++i) {
            end_ns = std::max(end_ns, round->done_ns[i]);
        }
        delete round;

        // Each of the |threads| makes |ITERATIONS| hand-offs, one after another.
        auto const per_handoff_ns = (end_ns - start_ns) / static_cast<i64>(threads * ITERATIONS);
        auto const over_ns = per_handoff_ns - config.section_us * 1000;
        if (end_ns <= start_ns || over_ns < 0) {
            log::error("waitkey.bench: the time stamps are out of order");
            return false;
        }

        out.value[0] = ns_to_thousandths_of_us(over_ns);
        return true;
    }

    /// The key's own work, run in a loop on this thread alone: nothing waits, so nothing but the
    /// work is timed.
    [[nodiscard]]
    auto run_key_round(Sample &out) -> bool {
        // Read through a volatile so that the compiler cannot fold the weight into a constant and
        // the division out of the loop; the key is made of a weight that is only known when the
        // waiter parks.
        volatile usize priority = NORMAL_PRIORITY;
        volatile i64 sink = 0;

        auto const clock_start = SteadyClock::now();
        for (usize i = 0; i < KEY_CALLS; ++i) {
            sink = to_sched_time(SteadyClock::now()).raw();
        }
        auto const clock_ns = (SteadyClock::now() - clock_start).count();

        auto const key_start = SteadyClock::now();
        for (usize i = 0; i < KEY_CALLS; ++i) {
            auto const arrived = to_sched_time(SteadyClock::now());
            sink = (arrived + to_virtual_time(scheduling_period(), priority_to_weight(priority)))
                       .raw();
        }
        auto const key_ns = (SteadyClock::now() - key_start).count();

        // Every store above has to happen, and a variable that is never read does not make it.
        static_cast<void>(sink);

        if (clock_ns <= 0 || key_ns <= 0) {
            log::error("waitkey.bench: the time stamps are out of order");
            return false;
        }

        // A sample is in thousandths of a nanosecond: the mean of |KEY_CALLS| calls.
        out.value[0] = static_cast<u64>(clock_ns) * 1000 / KEY_CALLS;
        out.value[1] = static_cast<u64>(key_ns) * 1000 / KEY_CALLS;
        return true;
    }

    [[nodiscard]]
    auto run_round(CpuNum const worker_cpu, Config const &config, Sample &out) -> bool {
        switch (config.kind) {
            case Kind::Key:
                return run_key_round(out);
            case Kind::Typical:
                return run_typical_round(worker_cpu, config, out);
            case Kind::Best:
                return run_best_round(worker_cpu, config, out);
            case Kind::Worst:
                return run_worst_round(worker_cpu, config, out);
        }
        return false;
    }

    /// Where the run's lines go, and whether its raw samples do too.
    struct Output {
        bench::Run const &run;
        bool csv;

        /// One raw sample; |thousandths| is the value in thousandths of |unit|.
        auto sample(char const *const config, char const *const metric, char const *const unit,
                    u64 const thousandths) const -> void {
            if (csv) {
                log::info("{}: csv: {},{},{},{}.{:03}", run.name(), config, metric, unit,
                          thousandths / 1000, thousandths % 1000);
            }
        }
    };

    auto report(Output const &out, usize const round, Config const &config, Sample const &s)
        -> void {
        auto const [metrics, count] = metrics_of(config.kind);
        for (usize i = 0; i < count; ++i) {
            log::info("{}: round {} {}: {} {}.{:03} {}", out.run.name(), round, config.name,
                      metrics[i].name, s.value[i] / 1000, s.value[i] % 1000, metrics[i].unit);
            if (round != 0) {
                out.sample(config.name, metrics[i].name, metrics[i].unit, s.value[i]);
            }
        }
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
        for (auto const &config: CONFIGS) {
            auto const [metrics, count] = metrics_of(config.kind);
            for (usize i = 0; i < count; ++i) {
                if (!run.measures(metrics[i].name, bench::Needs::AnyMachine)) {
                    return run.finish();
                }
            }
        }
        if (values.get<bool>("csv") && rounds == 1) {
            log::warn("waitkey.bench: one round is the warm-up alone, and prints no raw rows");
        }

        log::info("waitkey.bench: the high and heavy threads are {} levels above the rest",
                  HIGH_PRIORITY - NORMAL_PRIORITY);

        Pinned const pinned{cpus[0]};
        for (usize round = 0; round < rounds; ++round) {
            for (auto const &config: CONFIGS) {
                Sample sample;
                if (!run_round(cpus[1], config, sample)) {
                    return 1;
                }
                report(out, round, config, sample);
            }
        }
        return run.finish();
    }
} // namespace
} // namespace ours

GKTL_COMMAND(WaitKeyBench, "waitkey.bench", ours::waitkey_bench,
             "waitkey.bench [all] [csv] [rounds=N]: what the order of a wait queue is worth and "
             "costs: a hand-off, a holder passed ahead, a light waiter passed over");
