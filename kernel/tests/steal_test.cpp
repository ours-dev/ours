/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Steal.IdleCpuTakesQueuedThreadsByNodeAndAffinity: a CPU with nothing to run
// takes a queued thread from a busier CPU (Balancer::steal_work(),
// called by the idle thread before it halts, or by any CPU on another's
// scheduler), and where the NUMA node boundary falls. With one CPU holding
// the queue (the victim) and another idle and halted (the thief), each of a
// pair of CPUs on one node and a pair on two (when the machine has them):
//
//   - three threads that may run on either CPU, started pinned to the victim
//     and then let go: the thief is woken by a reschedule request and one of
//     them must run there, taken from the victim's queue, since nothing sleeps
//     or wakes to place one. This is the round that shows the thief can look
//     when woken, on either side of the boundary;
//   - two such threads, one running and one waiting: taken if the CPUs are on
//     one node, left alone if on two, where a second waiting thread is asked
//     for;
//   - three threads that may run only on the victim: the thief looks, the
//     queue is deep enough, and none of them may be taken. Only a thread the
//     thief is allowed to run is eligible, and nothing else decides this round;
//   - eight threads that may run on either: the thief takes its share of the
//     mean load of the CPUs it looks at, which is a number of threads that
//     depends on how many CPUs those are (two of eight over four CPUs, one over
//     eight), not one;
//   - the same call made from a CPU outside the pair on the thief's scheduler
//     (remote_rounds()): the thief takes, the count is the thief's, a set of
//     CPUs that has not the victim gives nothing, the mean is over the set the
//     call may take from, and a thief that is running something takes only what
//     fits.
//
// The thief's own counts of looks and takes (Balancer::num_steal_looks(),
// Balancer::num_steals()) tell a thief that looked and declined from
// one that was never woken, which no thread's position can.
//
// Steal.IdleThreadPreemptedInItsLookLooksAgain: an idle thread that is preempted
// in its look, before it halts, does not halt on what it saw before
// (IdlePowerThread::run()). A thread is woken on a CPU just as its idle thread looks,
// and runs there; the CPU is then asked to go offline, which runs the idle thread
// again with that thread still queued. The CPU goes offline at once, and does not
// halt first until its next timer.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/ipi_service.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/cpu_node_map.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/balancer.hpp>
#include <ours/task/cpu_hotplug.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/clock_source.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using task::AutoPreemptDisabler;
    using Balancer = task::Scheduler::Balancer;
    using task::Scheduler;
    using task::StealPolicy;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// Long enough for the threads to be queued behind the one running, and
    /// for the other CPU to have halted.
    constexpr auto SETTLE = Milliseconds(100);

    /// How soon a halted thief that a remote call woke must be running what it
    /// took. Woken, it did in 0.3 to 2 ms on the emulator. Left to its next
    /// timer it mostly took 13 to 200 ms; a thief with a timer due sooner passes
    /// without the wakeup, which was one run in eight with the wakeup removed.
    /// The emulator's CPUs share the host's, so the bound is four times the
    /// worst woken time.
    ///
    /// The thread taken stamps the time itself. A time taken by the thread that
    /// watches for it also holds how late that one's own sleeps end, which on a
    /// slow host alone is more than the bound.
    constexpr auto REMOTE_WAKE = Milliseconds(8);

    /// How long a take that must not happen is waited for. The thief looks
    /// once, when the reschedule request wakes it, and what it does is decided
    /// within microseconds; this is a margin, and the thief's count of looks
    /// is what says it did look.
    constexpr auto NOT_TAKEN_FOR = Milliseconds(300);
    /// How long a round that takes several threads is watched: many turns of
    /// each thread the thief took, of which up to four share the CPU.
    constexpr auto MANY_WATCH = Milliseconds(600);
    /// The most threads a round starts: 20 queue up behind the one running in the
    /// round that fills a batch.
    constexpr usize MAX_SPINNERS = 20;
    /// A spinner's CPUs are one bit each of a 32-bit word.
    static_assert(MAX_CPU <= 32, "a spinner records the CPUs it ran on in a u32");

    /// Sets a knob for as long as it lives, and puts it back as it was.
    class KnobSetting {
      public:
        KnobSetting(sched_domain::Knob const knob, usize const value)
            : m_knob(knob), m_before(StealPolicy::get(knob)) {
            m_set = StealPolicy::set(knob, value);
        }
        KnobSetting(KnobSetting const &) = delete;
        auto operator=(KnobSetting const &) -> KnobSetting & = delete;
        ~KnobSetting() {
            // The value saved was one the knob held, so it is in its range and the
            // knob takes it; there is nowhere to report a refusal from here.
            auto _ = StealPolicy::set(m_knob, m_before);
        }

        /// Whether the knob took the value.
        [[nodiscard]]
        auto took() const -> bool {
            return m_set;
        }

      private:
        sched_domain::Knob m_knob;
        usize m_before;
        bool m_set = false;
    };

    /// One spinning thread and the CPUs it has been seen on, one bit each.
    struct Spinner {
        std::atomic<bool> const *stop = nullptr;
        std::atomic<u32> cpus_seen{0};
        /// The CPU whose first run of this thread is timed, and when that was:
        /// the clock's epoch until it happens. Only the spinner writes the time.
        CpuNum thief = INVALID_CPU_NUM;
        std::atomic<TimePoint<>> first_on_thief{};
    };

    /// What the spinners share. It is on the heap and freed only once every
    /// spinner is joined, so a spinner never reads a state that is gone, and a
    /// round never shares one with the next.
    struct State {
        std::atomic<bool> stop{false};
        Spinner spinners[MAX_SPINNERS];

        explicit State(CpuNum const thief) {
            for (auto &spinner: spinners) {
                spinner.stop = &stop;
                spinner.thief = thief;
            }
        }
    };

    /// The CPU is read with interrupts off, so that it is the CPU the read
    /// happened on.
    auto spinner_routine(void *const arg) -> i32 {
        auto &spinner = *static_cast<Spinner *>(arg);
        while (!spinner.stop->load(std::memory_order_acquire)) {
            arch::AutoInterruptDisabler const no_interrupts;
            auto const cpu = Cpu::id();
            spinner.cpus_seen.fetch_or(u32{1} << cpu, std::memory_order_relaxed);
            if (cpu == spinner.thief &&
                spinner.first_on_thief.load(std::memory_order_relaxed) == TimePoint<>{}) {
                spinner.first_on_thief.store(time::SteadyClock::now(), std::memory_order_relaxed);
            }
        }
        return 0;
    }

    auto seen_on(Spinner const &spinner, CpuNum const cpu) -> bool {
        return (spinner.cpus_seen.load(std::memory_order_relaxed) & (u32{1} << cpu)) != 0;
    }

    struct Pair {
        CpuNum victim = INVALID_CPU_NUM;
        CpuNum thief = INVALID_CPU_NUM;
        bool same_node = false;
    };

    /// What one round does and what it saw.
    struct Round {
        /// Threads that start pinned to the victim and are then allowed on the
        /// thief, and threads that stay pinned to the victim.
        usize movable = 0;
        usize pinned = 0;
        /// Threads of the highest priority pinned to |heavy_cpu|, a third CPU:
        /// load that cannot move, and a lot of it.
        usize heavy = 0;
        CpuNum heavy_cpu = INVALID_CPU_NUM;
        /// Threads of the default priority pinned to the thief: it is running
        /// something, so it is not idle.
        usize on_thief = 0;

        /// How the thief is told to look: by a reschedule request, as a wakeup
        /// would, or by this test calling steal_work() on its scheduler
        /// from another CPU, for the CPUs of |victims|.
        enum class Look { Ipi, Remote };
        Look look = Look::Ipi;
        CpuMask victims = Cpu::online_mask();
        /// What the remote call answered, and the CPU it was made on.
        usize taken = 0;
        CpuNum caller = INVALID_CPU_NUM;
        /// How long to watch the thief for a spinner; the watch ends early
        /// when |stop_at_first| and one of the movable ones has been seen.
        Duration watch = LOST_AFTER;
        bool stop_at_first = true;

        bool set_up = false;
        bool movable_seen_on_thief = false;
        /// How long after the thief was asked to look the first movable one ran
        /// on it, by that one's own clock; zero when none did.
        Duration first_run = Duration::zero();
        /// The same as the watching thread saw it, which adds how late that
        /// thread woke from its own sleep: logged, never judged.
        Duration first_seen = Duration::zero();
        /// How many of the movable ones were seen on the thief by the end of
        /// the watch.
        usize movable_seen_count = 0;
        bool pinned_seen_on_thief = false;
        u64 looks = 0;
        u64 steals = 0;
    };

    /// Runs |round| on |pair|: the spinners start on the victim, the thief is
    /// woken by a reschedule request or by the call of a CPU that is not its
    /// own, and the thief is watched.
    auto run_round(Pair const pair, Round &round) -> void {
        // The threads that are kept off the thief by their affinity, and then
        // the ones that run on it.
        auto const foreign = round.movable + round.pinned + round.heavy;
        auto const total = foreign + round.on_thief;
        auto *const state = new (mm::ALLOC_KERNEL) State(pair.thief);
        if (state == nullptr) {
            log::error("steal: no memory for the test's state");
            FAIL("allocate the test's state");
        }

        Thread *threads[MAX_SPINNERS]{};
        auto spawned = true;
        for (usize i = 0; i < total; ++i) {
            auto priority = task::DEFAULT_PRIORITY;
            auto cpu = pair.victim;
            if (i >= round.movable + round.pinned && i < foreign) {
                priority = task::HIGHEST_PRIORITY;
                cpu = round.heavy_cpu;
            } else if (i >= foreign) {
                cpu = pair.thief;
            }
            threads[i] =
                Thread::spawn("steal.test/spin", spinner_routine, &state->spinners[i], priority);
            if (threads[i] == nullptr) {
                spawned = false;
                continue;
            }
            threads[i]->set_cpu_affinity_hard(CpuMask::of(cpu));
            // The thread is new, so it cannot already be running: resume()
            // only says whether it was, and nothing here depends on that.
            auto _ = threads[i]->resume();
        }
        EXPECT_TRUE(spawned, "the spinners start on one CPU");

        // The sleep result says only whether it was cut short, and the
        // interruptible mode is off, so it cannot be.
        auto _ = Thread::Current::sleep_for(SETTLE, task::Interruptible::No);
        auto kept_off = true;
        for (usize i = 0; i < foreign; ++i) {
            kept_off &= !seen_on(state->spinners[i], pair.thief);
        }
        EXPECT_TRUE(kept_off, "none runs on the other CPU while its affinity keeps it off");

        {
            // Off while the masks widen: a waiting thread let onto an idle CPU wakes it, and the
            // round is one look, asked for below.
            KnobSetting const quiet{sched_domain::Knob::Enabled, 0};
            EXPECT_TRUE(quiet.took(), "stealing off");
            for (usize i = 0; i < round.movable; ++i) {
                if (threads[i] != nullptr) {
                    threads[i]->set_cpu_affinity_hard(CpuMask::of(pair.victim) |
                                                      CpuMask::of(pair.thief));
                }
            }
        }

        // An idle thief is halted, with no tick: it looks at the queues when
        // something wakes it, so the test wakes it, as the reschedule request a
        // real wakeup would send.
        auto const looks_before = Balancer::num_steal_looks(pair.thief);
        auto const steals_before = Balancer::num_steals(pair.thief);
        // Before the ask: a thief that is woken can run what it took before the
        // call that woke it has returned.
        auto const asked_at = time::SteadyClock::now();
        if (round.look == Round::Look::Ipi) {
            IpiService::send_resched(pair.thief);
        } else {
            // From this CPU on the thief's scheduler. An idle thief is halted
            // and is woken by the call when it takes something. The CPU is
            // read with preemption off, so that it is the one the call is made
            // on.
            AutoPreemptDisabler const no_preemption;
            round.caller = Cpu::id();
            round.taken = Balancer::steal_work(pair.thief, round.victims);
        }

        auto const give_up = time::SteadyClock::now() + round.watch;
        while (time::SteadyClock::now() < give_up) {
            for (usize i = 0; i < round.movable; ++i) {
                round.movable_seen_on_thief |= seen_on(state->spinners[i], pair.thief);
            }
            if (round.movable_seen_on_thief && round.first_seen == Duration::zero()) {
                round.first_seen = time::SteadyClock::now() - asked_at;
            }
            if (round.movable_seen_on_thief && round.stop_at_first) {
                break;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        for (usize i = 0; i < round.movable; ++i) {
            auto const &spinner = state->spinners[i];
            if (!seen_on(spinner, pair.thief)) {
                continue;
            }
            round.movable_seen_count += 1;
            // Seen there and not yet stamped: a watch that ends at the first
            // sighting can read between the two.
            auto const ran_at = spinner.first_on_thief.load(std::memory_order_relaxed);
            if (ran_at == TimePoint<>{}) {
                continue;
            }
            auto const ran_after = Duration(ran_at - asked_at);
            if (round.first_run == Duration::zero() || ran_after < round.first_run) {
                round.first_run = ran_after;
            }
        }
        for (usize i = round.movable; i < foreign; ++i) {
            round.pinned_seen_on_thief |= seen_on(state->spinners[i], pair.thief);
        }
        round.looks = Balancer::num_steal_looks(pair.thief) - looks_before;
        round.steals = Balancer::num_steals(pair.thief) - steals_before;

        state->stop.store(true, std::memory_order_release);
        auto joined = true;
        for (usize i = 0; i < total; ++i) {
            joined &= threads[i] != nullptr &&
                      threads[i]->join(nullptr, time::Deadline::at(time::SteadyClock::now() +
                                                                   LOST_AFTER)) == Status::Ok;
        }
        EXPECT_TRUE(joined, "the spinners are joined");
        if (joined) {
            delete state;
        }
        round.set_up = joined && spawned;
    }

    /// The first two CPUs, from the highest, that are on one node, and the
    /// first two that are on two: the test thread is most likely on CPU 0, and
    /// it is better kept off the pair. Returns how many pairs were found.
    auto find_pairs(Pair (&pairs)[2]) -> usize {
        CpuNum cpus[MAX_CPU];
        usize count = 0;
        Cpu::online_mask().for_each([&](CpuNum const cpu) { cpus[count++] = cpu; });

        auto found_same = false;
        auto found_other = false;
        for (usize i = count; i-- > 0;) {
            for (usize j = i; j-- > 0;) {
                auto const same =
                    mm::CpuNodeMap::node_of(cpus[i]) == mm::CpuNodeMap::node_of(cpus[j]);
                if (same && !found_same) {
                    pairs[0] = Pair{.victim = cpus[i], .thief = cpus[j], .same_node = true};
                    found_same = true;
                }
                if (!same && !found_other) {
                    pairs[1] = Pair{.victim = cpus[i], .thief = cpus[j], .same_node = false};
                    found_other = true;
                }
            }
        }

        usize found = 0;
        if (found_same) {
            pairs[found++] = pairs[0];
        }
        if (found_other) {
            pairs[found++] = pairs[1];
        }
        return found;
    }

    /// |total| threads that may run on the victim or the thief queue up on the
    /// victim, the thief is woken, and what it takes is checked against what
    /// the mean of the CPUs it looks at allows. Nobody else can take them (they
    /// may run only on those two), so the count is the algorithm's.
    ///
    /// The mean is over the thief and every CPU of the tiers up to the one with
    /// the victim, and the load is |total| threads, or one more for the instant
    /// the test thread itself is runnable. Each thread weighs the same, so the
    /// first is taken, and one more for each whole thread the mean has left,
    /// up to the tier's batch: total / cpus, at least 1 and at most the batch.
    auto many_round(Pair const pair, usize const total) -> void {
        static_assert(MAX_SPINNERS >= 20, "the largest round starts twenty threads");
        // Long enough for every thread taken to have had a turn on the thief.
        Round many{.movable = total, .watch = MANY_WATCH, .stop_at_first = false};
        run_round(pair, many);

        usize cpus = 1;
        usize batch = 1;
        for (auto const &domain: Balancer::Current::get(pair.thief).domains().view()) {
            cpus += (domain.span & Cpu::online_mask()).count();
            if (domain.span.test(pair.victim)) {
                batch = StealPolicy::max_batch(domain.kind);
                break;
            }
        }
        auto const share = [&](usize const threads) -> usize {
            auto taken = threads / cpus;
            if (taken > batch) {
                taken = batch;
            }
            if (taken < 1) {
                taken = 1;
            }
            return taken;
        };
        log::info("steal: took {} of {}, the mean over {} CPUs allows {} to {}, batch {}",
                  many.steals, total, cpus, share(total), share(total + 1), batch);
        EXPECT_TRUE(many.steals >= share(total) && many.steals <= share(total + 1),
                    "the idle CPU takes its share of the mean");
        EXPECT_EQ(many.movable_seen_count, many.steals,
                  "and the threads it took are the ones seen running on it");
    }

    /// A third CPU of the thief's view, other than the thief, the victim and
    /// |except|: the first one in the tiers up to the one with the victim.
    /// INVALID_CPU_NUM when there is none.
    auto third_cpu(Pair const pair, CpuNum const except = INVALID_CPU_NUM) -> CpuNum {
        for (auto const &domain: Balancer::Current::get(pair.thief).domains().view()) {
            auto others = domain.span & Cpu::online_mask();
            others.set(pair.victim, false);
            others.set(pair.thief, false);
            if (except != INVALID_CPU_NUM) {
                others.set(except, false);
            }
            auto found = INVALID_CPU_NUM;
            others.for_each([&](CpuNum const cpu) {
                if (found == INVALID_CPU_NUM) {
                    found = cpu;
                }
            });
            if (found != INVALID_CPU_NUM) {
                return found;
            }
            if (domain.span.test(pair.victim)) {
                break;
            }
        }
        return INVALID_CPU_NUM;
    }

    /// Three queue up on the victim, and a third CPU runs one thread of the
    /// highest priority, which weighs as many default threads as the machine has
    /// CPUs and more. Nothing waits behind it, so that CPU is not a victim, but
    /// the mean of the CPUs the thief looks at is above the victim's load (with
    /// no more than eight of them), so there is no amount to take. The thief
    /// takes the one thread that waits all the same, and no more: an idle CPU
    /// does not halt next to a waiting thread because other load raised the
    /// mean. (Four such threads would make that CPU the busiest, a victim whose
    /// threads cannot move, and hide this one: repair item 23.)
    auto heavy_round(Pair const pair) -> void {
        auto const third = third_cpu(pair);
        if (third == INVALID_CPU_NUM) {
            log::info("steal: no third CPU in the thief's view, the heavy round is not run");
            return;
        }
        Round heavy{.movable = 3,
                    .heavy = 1,
                    .heavy_cpu = third,
                    .watch = NOT_TAKEN_FOR,
                    .stop_at_first = false};
        run_round(pair, heavy);
        log::info("steal: with a heavy thread on CPU {}, took {} of 3", third, heavy.steals);
        EXPECT_EQ(heavy.steals, u64{1},
                  "the idle CPU takes the one waiting thread although the mean is above its "
                  "victim");
    }

    /// The test thread kept on one CPU for the length of a scope, so that the
    /// calls it makes are made from a CPU that is neither the thief nor the
    /// victim. Nothing is done on a machine that has no such CPU: the calls are
    /// then made wherever the thread is, and the rounds do not claim otherwise.
    class CallerHome {
      public:
        explicit CallerHome(CpuNum const cpu) : m_cpu(cpu) {
            if (m_cpu == INVALID_CPU_NUM) {
                return;
            }
            Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(m_cpu));
            // The thread moves at its next reschedule, which the sleep is.
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        ~CallerHome() {
            if (m_cpu != INVALID_CPU_NUM) {
                Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
            }
        }

        CallerHome(CallerHome const &) = delete;
        auto operator=(CallerHome const &) -> CallerHome & = delete;

        [[nodiscard]]
        auto cpu() const -> CpuNum {
            return m_cpu;
        }

      private:
        CpuNum m_cpu;
    };

    /// The scheduler of the thief is called from a CPU that is not its own,
    /// which is not the thief's idle thread: a balancer on one CPU making
    /// another take work. Four rounds: the thief is idle and the victim is
    /// named; the mean is over the set the call may take from, not over the
    /// machine; the victim is not among the CPUs it may take from; the thief is
    /// running something, and so takes only what leaves the victim no lighter
    /// than itself.
    auto remote_rounds(Pair const pair) -> void {
        auto const caller_cpu = third_cpu(pair);
        if (caller_cpu == INVALID_CPU_NUM) {
            log::info("steal: no third CPU in the thief's view, remote rounds are not run");
            return;
        }
        CallerHome const home{caller_cpu};
        log::info("steal: remote rounds, called from CPU {} (thief {}, victim {})", home.cpu(),
                  pair.thief, pair.victim);
        auto kind = sched_domain::TierKind::OtherNode;
        if (pair.same_node) {
            kind = sched_domain::TierKind::SameNode;
        }

        {
            Round round{.movable = 3, .watch = NOT_TAKEN_FOR, .stop_at_first = false};
            round.look = Round::Look::Remote;
            round.victims = CpuMask::of(pair.victim);
            run_round(pair, round);
            EXPECT_TRUE(home.cpu() == INVALID_CPU_NUM || round.caller == home.cpu(),
                        "the call was made from a CPU outside the pair");
            log::info("steal: ran on the thief {} us after the call, seen there after {} us",
                      static_cast<i64>(round.first_run.count() / 1000),
                      static_cast<i64>(round.first_seen.count() / 1000));
            EXPECT_GE(round.taken, 1u, "a call on the thief's scheduler takes a thread");
            // The count kept for the thief, whoever made the call.
            EXPECT_TRUE(round.steals == round.taken && round.looks >= 1,
                        "and it is counted for the thief");
            EXPECT_EQ(round.movable_seen_count, round.taken,
                      "and the threads taken are the ones seen running on it");
            // A thief that is halted is woken by the call. One that is not
            // looks at its queue when its next timer fires.
            EXPECT_TRUE(round.first_run > Duration::zero() && round.first_run < REMOTE_WAKE,
                        "and the thief that was halted runs them at once");
        }

        {
            // Eight wait on the victim and the set holds the victim alone: the
            // mean is over the thief and the victim, four threads' worth, and
            // the batch is what is taken. A mean over the machine would leave
            // two on four CPUs and one on eight.
            Round round{.movable = 8, .watch = NOT_TAKEN_FOR, .stop_at_first = false};
            round.look = Round::Look::Remote;
            round.victims = CpuMask::of(pair.victim);
            run_round(pair, round);
            auto const batch = StealPolicy::max_batch(kind);
            log::info("steal: the mean over the set the call may take from: took {} of 8, "
                      "batch {}",
                      round.taken, batch);
            EXPECT_EQ(round.taken, batch, "the mean of a call is over the CPUs it may take from");
        }

        {
            // The victim is not in the set the call may take from: a CPU of the
            // thief's view that is not the victim, or none at all.
            auto others = CpuMask{};
            auto const other = third_cpu(pair, home.cpu());
            if (other != INVALID_CPU_NUM) {
                others = CpuMask::of(other);
            }
            Round round{.movable = 3, .watch = NOT_TAKEN_FOR, .stop_at_first = false};
            round.look = Round::Look::Remote;
            round.victims = others;
            run_round(pair, round);
            // Judged by the call's answer. The thief is a CPU like the others,
            // and anything that wakes it (another subsystem's timer, an IPI)
            // makes its own idle thread look with the whole machine in view,
            // which takes the threads this round has queued: so what it counts
            // and what is seen on it are not the call's.
            EXPECT_TRUE(round.taken == 0 && round.looks >= 1,
                        "a call that may not take from the victim takes nothing");
        }

        {
            // The thief runs a thread of its own, and every CPU is in view. It
            // holds two fewer than the victim, so it takes one, however little
            // the mean of the CPUs in view leaves it short; a second would make
            // the victim the lighter one. The thief's own periodic look may get
            // there before the call, so what counts is what moved in all.
            Round round{
                .movable = 3, .on_thief = 1, .watch = NOT_TAKEN_FOR, .stop_at_first = false};
            round.look = Round::Look::Remote;
            run_round(pair, round);
            log::info("steal: a busy thief took {} of 3, {} by the call", round.movable_seen_count,
                      round.taken);
            EXPECT_TRUE(round.movable_seen_count == 1 && round.taken <= 1 && round.looks >= 1,
                        "a thief that is running something takes what evens the two out, "
                        "and no more");
        }
    }

    /// The knobs steer the look. Each is set, a round is run, and the knob is
    /// put back: stealing off, the batch at one, the threshold above the queue.
    auto knob_rounds(Pair const pair) -> void {
        auto kind = sched_domain::TierKind::OtherNode;
        if (pair.same_node) {
            kind = sched_domain::TierKind::SameNode;
        }

        {
            KnobSetting const off{sched_domain::Knob::Enabled, 0};
            EXPECT_TRUE(off.took(), "stealing is switched off");
            Round round{.movable = 3, .watch = NOT_TAKEN_FOR, .stop_at_first = false};
            run_round(pair, round);
            EXPECT_TRUE(round.set_up && round.looks == 0 && round.steals == 0 &&
                            !round.movable_seen_on_thief,
                        "and the idle CPU does not look");
        }

        {
            KnobSetting const one{sched_domain::max_batch_knob(kind), 1};
            EXPECT_TRUE(one.took(), "the batch is set to one");
            // The expectation of many_round() reads the knob: a batch of one. The
            // round tells the knob from the mean only while twenty threads over the
            // CPUs in view leave two or more (up to ten CPUs); on a bigger machine
            // it passes whatever the knob says.
            many_round(pair, 20);
        }

        {
            KnobSetting const high{sched_domain::min_runnable_knob(kind), 9};
            EXPECT_TRUE(high.took(), "the threshold is set above the queue");
            Round round{.movable = 3, .watch = NOT_TAKEN_FOR, .stop_at_first = false};
            run_round(pair, round);
            EXPECT_TRUE(round.looks >= 1 && round.steals == 0 && !round.movable_seen_on_thief,
                        "and a queue shorter than it is looked at and left");
        }
    }

    auto test_pair(Pair const pair) -> void {
        char const *node = "another";
        if (pair.same_node) {
            node = "the same";
        }
        log::info("steal: CPU {} has the queue, CPU {} is idle, on {} node", pair.victim,
                  pair.thief, node);

        // Three queue up behind the one running: worth taking from any node.
        Round deep{.movable = 3};
        run_round(pair, deep);
        EXPECT_TRUE(deep.movable_seen_on_thief, "an idle CPU takes a thread that waits");
        EXPECT_GE(deep.steals, u64{1}, "and counts it");
        // The time it spent: some, and the longest call no longer than all of them.
        auto const in_all = Balancer::steal_nanoseconds(pair.thief);
        auto const longest = Balancer::longest_steal_nanoseconds(pair.thief);
        EXPECT_TRUE(in_all > 0 && longest > 0 && longest <= in_all, "and times its looks");

        // One waits behind the one running: taken on the same node only.
        Round shallow{.movable = 2};
        if (!pair.same_node) {
            shallow.watch = NOT_TAKEN_FOR;
            shallow.stop_at_first = false;
        }
        run_round(pair, shallow);
        EXPECT_GE(shallow.looks, u64{1}, "the idle CPU looked at the one that waits");
        if (pair.same_node) {
            EXPECT_TRUE(shallow.movable_seen_on_thief, "and took it, from its own node");
        } else {
            EXPECT_TRUE(!shallow.movable_seen_on_thief && shallow.steals == 0,
                        "and left it, from another node");
        }

        // Threads that may not run on the thief: it looks, and takes none.
        Round pinned{.pinned = 3, .watch = NOT_TAKEN_FOR, .stop_at_first = false};
        run_round(pair, pinned);
        EXPECT_GE(pinned.looks, u64{1}, "the idle CPU looked at a queue of pinned threads");
        EXPECT_TRUE(!pinned.pinned_seen_on_thief && pinned.steals == 0, "and took none of them");

        // Eight queue up behind the one running: the thief takes its share of the
        // mean, which is less than a full batch.
        many_round(pair, 8);
        // Twenty: more than a full batch is the mean's share on a machine of up
        // to five CPUs, and the batch is what is taken.
        many_round(pair, 20);

        heavy_round(pair);

        knob_rounds(pair);

        remote_rounds(pair);
    }

    KTEST(Steal, IdleCpuTakesQueuedThreadsByNodeAndAffinity) {
        if (Cpu::online_mask().count() < 2) {
            KTEST_SKIP("one CPU only");
        }

        // The rounds are written for the defaults of the knobs: an image that
        // sets one on its command line, or `steal.policy` run before this, would
        // fail them for no fault of the code. So each is set to its default for
        // the length of the test, and put back as it was.
        auto const default_of = [](sched_domain::Knob const knob) -> usize {
            return sched_domain::knob_info(knob).default_value;
        };
        // Each round measures one look, so a busy CPU is not to look again by itself.
        KnobSetting const no_balance{sched_domain::Knob::BalancePeriodMs, 0};
        EXPECT_TRUE(no_balance.took(), "periodic balancing off");
        KnobSetting const enabled{sched_domain::Knob::Enabled,
                                  default_of(sched_domain::Knob::Enabled)};
        KnobSetting const same_min{sched_domain::Knob::MinRunnableSameNode,
                                   default_of(sched_domain::Knob::MinRunnableSameNode)};
        KnobSetting const other_min{sched_domain::Knob::MinRunnableOtherNode,
                                    default_of(sched_domain::Knob::MinRunnableOtherNode)};
        KnobSetting const same_batch{sched_domain::Knob::MaxBatchSameNode,
                                     default_of(sched_domain::Knob::MaxBatchSameNode)};
        KnobSetting const other_batch{sched_domain::Knob::MaxBatchOtherNode,
                                      default_of(sched_domain::Knob::MaxBatchOtherNode)};

        Pair pairs[2];
        auto const found = find_pairs(pairs);
        for (usize i = 0; i < found; ++i) {
            test_pair(pairs[i]);
        }
    }

    /// How many times a thread is woken in the CPU's look. One in the look is
    /// enough to show an idle thread that does not look again.
    constexpr usize LOOK_ROUNDS = 4;
    /// How long the CPU idles before each: under Fair a waker asks the idle
    /// thread to be preempted once per slice the idle thread has run.
    constexpr auto IDLE_FOR = Milliseconds(70);
    /// How long the caller watches for the look it asked for.
    constexpr auto LOOK_WITHIN = Milliseconds(5);
    /// How long the thread may be off the CPU as it is moved to another. The move
    /// takes under 2 ms on the emulator; a CPU that halts first waits for its
    /// lockup heartbeat, up to a second.
    constexpr auto MOVED_WITHIN = Milliseconds(50);

    /// The thread's record: that it runs on the target, when it last did, and
    /// when it first ran on another CPU. The times are written before the flags.
    struct Moved {
        CpuNum target = INVALID_CPU_NUM;
        std::atomic<bool> is_there{false};
        std::atomic<bool> is_elsewhere{false};
        TimePoint<> last_there;
        TimePoint<> first_elsewhere;
    };
    Moved MOVED;

    /// Runs on the target until it finds itself on another CPU. The CPU and the
    /// time are read with preemption off, so on one CPU.
    auto run_until_moved(void *const arg) -> i32 {
        auto &moved = *static_cast<Moved *>(arg);
        for (;;) {
            AutoPreemptDisabler const no_preemption;
            auto const now = time::SteadyClock::now();
            if (Cpu::id() != moved.target) {
                moved.first_elsewhere = now;
                moved.is_elsewhere.store(true, std::memory_order_release);
                return 0;
            }
            moved.last_there = now;
            moved.is_there.store(true, std::memory_order_release);
        }
    }

    auto wait_for(std::atomic<bool> const &flag) -> bool {
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!flag.load(std::memory_order_acquire)) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// Has the idle |cpu| look for a thread to take, and resumes |thread| there as
    /// soon as the look has begun. Preemption is off so that nothing comes
    /// between the two. False if no look was seen; |thread| is resumed all the
    /// same.
    ///
    /// The look is asked for by an IPI with nothing to do, which ends the halt. A
    /// reschedule request would end it too, but also charge the idle thread for
    /// the time it has run, and the waker would then not ask for its preemption.
    auto resume_in_look(CpuNum const cpu, Thread *const thread) -> bool {
        AutoPreemptDisabler const no_preemption;
        auto const looks = Balancer::num_steal_looks(cpu);
        auto const give_up = time::SteadyClock::now() + LOOK_WITHIN;
        IpiService::send_event(cpu, IpiService::Event::Generic);
        auto seen = false;
        while (!seen && time::SteadyClock::now() < give_up) {
            seen = Balancer::num_steal_looks(cpu) != looks;
        }
        auto _ = thread->resume();
        return seen;
    }

    KTEST(Steal, IdleThreadPreemptedInItsLookLooksAgain) {
#ifndef CONFIG_CPU_HOTPLUG
        KTEST_SKIP("CPU hotplug is not built in, so no CPU can be asked to go offline");
#endif
        if (!StealPolicy::enabled()) {
            KTEST_SKIP("stealing is off, so an idle CPU does not look for a thread");
        }
        auto target = INVALID_CPU_NUM;
        Cpu::online_mask().for_each([&target](CpuNum const cpu) {
            if (cpu != time::ClockSource::Default::cpunum() && cpu != Cpu::id()) {
                target = cpu;
            }
        });
        if (target == INVALID_CPU_NUM) {
            KTEST_SKIP("no CPU but the boot CPU and this one, nothing to take offline");
        }

        auto const deadline = [] {
            return time::Deadline::at(time::SteadyClock::now() + LOST_AFTER);
        };
        usize looks_seen = 0;
        auto longest = Duration::zero();
        for (usize round = 0; round < LOOK_ROUNDS; ++round) {
            MOVED.target = target;
            MOVED.is_there.store(false, std::memory_order_relaxed);
            MOVED.is_elsewhere.store(false, std::memory_order_relaxed);
            auto *const thread =
                Thread::spawn("steal.test/moved", run_until_moved, &MOVED, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(thread, "spawn the thread to be moved");
            thread->set_cpu_affinity_hard(CpuMask::of(target));
            auto _ = Thread::Current::sleep_for(IDLE_FOR, task::Interruptible::No);

            looks_seen += static_cast<usize>(resume_in_look(target, thread));
            ASSERT_TRUE(wait_for(MOVED.is_there), "the thread runs on the CPU it was woken on");
            // It may move, but not before the CPU is asked to go offline: taken by another
            // CPU, it would leave the queue empty, and the idle thread right to halt.
            KnobSetting const no_stealing{sched_domain::Knob::Enabled, 0};
            ASSERT_TRUE(no_stealing.took(), "stealing is turned off");
            thread->set_cpu_affinity_hard(cpu_possible_mask());

            ASSERT_OK(task::take_cpu_offline(target, deadline()), "the CPU goes offline");
            ASSERT_TRUE(wait_for(MOVED.is_elsewhere), "the thread runs on another CPU");
            auto const off_cpu = Duration(MOVED.first_elsewhere - MOVED.last_there);
            if (off_cpu > longest) {
                longest = off_cpu;
            }
            ASSERT_OK(thread->join(nullptr, deadline()), "the moved thread is joined");
            ASSERT_OK(task::bring_cpu_online(target), "the CPU comes back");
        }
        log::info("steal: cpu {}: {} of {} threads woken in its look, the longest move {} us",
                  target, looks_seen, LOOK_ROUNDS, longest.count() / 1000);
        EXPECT_TRUE(looks_seen > 0, "the CPU is seen to look for a thread to take");
        EXPECT_TRUE(longest <= MOVED_WITHIN,
                    "a CPU asked to go offline does so at once, and does not halt first");
    }
} // namespace
} // namespace ours
