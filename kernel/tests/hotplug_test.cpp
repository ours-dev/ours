/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Hotplug.TakesACpuOfflineAndBringsItBackTwice: the highest online CPU taken
// offline, halted, and brought back through the AP trampoline, twice
// (task::take_cpu_offline(), task::bring_cpu_online(); steps 2 and 3 of
// .agents/tasks/archive/2610/cpu-hotplug/PLAN.md). Without CPU hotplug built in, only that
// both answer NotSupported. What it checks, in order:
//
//   - the refusals: a CPU that is not possible (InvArgs), the boot CPU
//     (NotSupported), bringing back a CPU that is online (BadState);
//   - threads spinning across every CPU, some of them on the one going
//     offline, and a thread asleep there whose timer is on its queue;
//   - once it is offline: it is neither online nor active, its idle thread
//     says so, no spinner runs there and every one still runs, the sleeper
//     wakes on time elsewhere (its timer moved with the queue), and a
//     sync_exec() over every possible CPU returns;
//   - once it is back: online, active, a thread pinned to it runs there and
//     sleeps and wakes there (its timers run again), and a Dpc enqueued there
//     runs there (its workers run again);
//   - the same a second time;
//   - a thread running on the CPU as it goes offline, moved to a CPU that is
//     idle, runs there at once, not at that CPU's next interrupt
//     (check_moved_to_idle());
//   - a sampling session stopped while the CPU is away starts again at once
//     after it is back (check_sampler());
//   - a CPU asked to go offline while a thread holds it with preemption off
//     misses the deadline, and the transition is withdrawn: it goes on
//     running (check_offline_withdrawn());
//   - a CPU started with its deadline already passed is withdrawn on its way
//     in, halts again when it arrives, stays offline, and a second start
//     brings it back (check_start_withdrawn()).
//
// Hotplug.ComingBackIsAHeartbeat: the lockup detector sees a CPU that has come
// back as one that beats, however soon it leaves again.
//
// Hotplug.ARequestAsTheCpuComesBackIsAnswered: a CPU that has work queued before
// its idle thread is back in the idle loop runs that work first, and is asked to
// go offline meanwhile. It goes, and does not lose the request as its idle thread
// carries on into the loop.
//
// Hotplug.AStopThatTimesOutLeavesEveryWorkerServing: a Dpc that holds a worker past
// the deadline keeps the CPU online, with a worker at each level.
//
// Hotplug.AHookThatFailsKeepsTheCpuOffline: a CPU whose hook fails on the way in goes
// back to being offline, the hooks that had run undone, and can be started again.
//
// No thread pinned to the CPU sleeps while it goes offline: one that woke there
// would fail selection's assertion, as the design says it must. One that stays
// runnable is left in the CPU's queue, and runs on once the CPU is back.
#include <ours/cpu.hpp>
#include <ours/cpu_hotplug_hook.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/dpc.hpp>
#include <ours/ipi_service.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/sampler_dispatcher.hpp>
#include <ours/sampler.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/cpu_hotplug.hpp>
#include <ours/task/idle_power_thread.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/clock_source.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <ktest/thread_group.hpp>
#include <lockup_detector/lockup_detector.hpp>
#include <logz4/log.hpp>
#include <ustl/box.hpp>
#include <ustl/option.hpp>

namespace ours {
namespace {
    using task::IdlePowerThread;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// How long the spinners run with the CPU offline before they are first
    /// looked at.
    constexpr auto OFFLINE_FOR = Milliseconds(100);
    /// How long the sleeper sleeps, and how late it may wake. Long enough for
    /// the CPU to go offline meanwhile: that waits for its Dpc workers to
    /// get the CPU, behind the spinners on it.
    constexpr auto SLEEP_FOR = Seconds(1);
    constexpr auto WAKE_LATE_BY = Milliseconds(500);
    /// Spinners per online CPU, so that some are on every CPU.
    constexpr usize SPINNERS_PER_CPU = 2;
    constexpr usize MAX_SPINNERS = SPINNERS_PER_CPU * MAX_CPU;

    auto deadline_after(Duration const delta) -> time::Deadline {
        return time::Deadline::at(time::SteadyClock::now() + delta);
    }

    template <typename Condition>
    auto poll_until(Condition const &condition) -> bool {
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!condition()) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// One spinner's record: how far it has got, whether it ran on the CPU
    /// before it went offline, and whether it ran there while it was.
    struct Spinner {
        std::atomic<u64> rounds{0};
        std::atomic<bool> ran_there{false};
        std::atomic<bool> ran_there_offline{false};
    };

    /// The test's state, on the heap and freed only once every thread that
    /// reads it has been joined.
    struct State {
        CpuNum target = INVALID_CPU_NUM;
        std::atomic<bool> stop{false};
        std::atomic<bool> offline{false};
        usize num_spinners = 0;
        Spinner spinners[MAX_SPINNERS];

        /// The sleeper: asleep on the target, with its timer there.
        std::atomic<bool> asleep_there{false};
        std::atomic<bool> woke{false};
        std::atomic<CpuNum> woke_on{INVALID_CPU_NUM};
        TimePoint<> slept_at;
        TimePoint<> woke_at;

        /// The pinned probe run after the CPU is back.
        std::atomic<CpuNum> pinned_ran_on{INVALID_CPU_NUM};
        std::atomic<CpuNum> pinned_woke_on{INVALID_CPU_NUM};
        std::atomic<u32> dpc_runs{0};
        std::atomic<CpuNum> dpc_ran_on{INVALID_CPU_NUM};
    };

    struct SpinnerArg {
        State *state;
        Spinner *spinner;
    };
    SpinnerArg SPINNER_ARGS[MAX_SPINNERS];

    /// The CPU and the flag are read with interrupts off, so in one instant:
    /// read one after the other with them on, a spinner could read the
    /// target as its CPU, be moved off it as the CPU went offline, and read
    /// the flag set, having run there only before. The flag is set only once
    /// the CPU is offline and cleared before it comes back.
    auto spinner_routine(void *const arg) -> i32 {
        auto &[state, spinner] = *static_cast<SpinnerArg *>(arg);
        while (!state->stop.load(std::memory_order_acquire)) {
            {
                arch::AutoInterruptDisabler const no_interrupts;
                if (Cpu::id() == state->target) {
                    spinner->ran_there.store(true, std::memory_order_relaxed);
                    if (state->offline.load(std::memory_order_acquire)) {
                        spinner->ran_there_offline.store(true, std::memory_order_relaxed);
                    }
                }
            }
            spinner->rounds.fetch_add(1, std::memory_order_relaxed);
        }
        return 0;
    }

    /// Started pinned to the target, so that it is there; it widens its own
    /// affinity before it sleeps, so that it is not pinned when the CPU goes
    /// offline, while its sleep's timer is on the target's queue.
    auto sleeper_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(cpu_possible_mask());
        if (Cpu::id() != state.target) {
            return 1;
        }
        state.slept_at = time::SteadyClock::now();
        state.asleep_there.store(true, std::memory_order_release);
        auto _ = Thread::Current::sleep_for(SLEEP_FOR, task::Interruptible::No);
        state.woke_at = time::SteadyClock::now();
        state.woke_on.store(Cpu::id(), std::memory_order_relaxed);
        state.woke.store(true, std::memory_order_release);
        return 0;
    }

    auto dpc_routine(Dpc *const dpc) -> void {
        auto &state = *dpc->arg<State>();
        state.dpc_ran_on.store(Cpu::id(), std::memory_order_relaxed);
        state.dpc_runs.fetch_add(1, std::memory_order_release);
    }

    /// Pinned to the target once it is back: where it runs, where it wakes
    /// after a sleep, and a Dpc it enqueues there.
    struct PinnedArg {
        State *state;
        Dpc *dpc;
    };

    auto pinned_routine(void *const arg) -> i32 {
        auto &[state, dpc] = *static_cast<PinnedArg *>(arg);
        state->pinned_ran_on.store(Cpu::id(), std::memory_order_relaxed);
        auto _ = Thread::Current::sleep_for(Milliseconds(10), task::Interruptible::No);
        state->pinned_woke_on.store(Cpu::id(), std::memory_order_relaxed);
        auto _ = DpcRunner::enqueue(*dpc, DpcRunner::Level::Normal);
        return 0;
    }

    auto start(auto &threads, char const *const name, Thread::StartRoutine const routine,
               void *const arg, ustl::Option<CpuNum> const pinned) -> Thread * {
        auto *const thread = threads.spawn(name, routine, arg, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            return nullptr;
        }
        if (pinned.is_some()) {
            thread->set_cpu_affinity_hard(CpuMask::of(pinned.value()));
        }
        auto _ = thread->resume();
        return thread;
    }

    auto join(auto &threads, Thread *const thread) -> bool {
        return thread != nullptr && threads.join(thread, nullptr, LOST_AFTER) == Status::Ok;
    }

    auto count_task(void *const context) -> void {
        static_cast<std::atomic<u32> *>(context)->fetch_add(1, std::memory_order_relaxed);
    }

    /// A thread pinned to the target runs there and wakes there from a sleep,
    /// and a Dpc it enqueues there runs there: the CPU's timers and Dpc
    /// workers run.
    auto check_runs_there(State &state) -> void {
        auto const target = state.target;
        state.dpc_runs.store(0, std::memory_order_relaxed);
        auto *const dpc = new (mm::ALLOC_KERNEL) Dpc(dpc_routine, &state);
        auto arg = PinnedArg{&state, dpc};
        ktest::ThreadGroup threads;
        auto const ran = dpc != nullptr && start(threads, "hotplug.test/pinned", pinned_routine,
                                                 &arg, ustl::Option<CpuNum>(target)) != nullptr;
        threads.finish();
        EXPECT_TRUE(ran && state.pinned_ran_on.load(std::memory_order_relaxed) == target &&
                        state.pinned_woke_on.load(std::memory_order_relaxed) == target,
                    "a thread pinned to it runs there, and wakes there from a sleep");
        auto const dpc_ran =
            poll_until([&state] { return state.dpc_runs.load(std::memory_order_acquire) == 1; }) &&
            state.dpc_ran_on.load(std::memory_order_relaxed) == target;
        EXPECT_TRUE(dpc_ran, "a Dpc enqueued there runs there");
        if (dpc_ran) {
            // Its callback may still be returning.
            auto _ = DpcRunner::cancel_sync(*dpc);
            delete dpc;
        }
    }

    /// One round trip. False when the CPU could not be brought back, after
    /// which nothing more is tried.
    auto round_trip(State &state, u32 const round) -> bool {
        auto const target = state.target;
        log::info("hotplug: round {}: CPU {}", round, target);

        state.asleep_there.store(false, std::memory_order_relaxed);
        state.woke.store(false, std::memory_order_relaxed);
        ktest::ThreadGroup threads;
        auto *const sleeper = start(threads, "hotplug.test/sleeper", sleeper_routine, &state,
                                    ustl::Option<CpuNum>(target));
        EXPECT_TRUE(sleeper != nullptr && poll_until([&state] {
                        return state.asleep_there.load(std::memory_order_acquire);
                    }),
                    "a thread falls asleep on the CPU");

        auto const offline = task::take_cpu_offline(target, deadline_after(LOST_AFTER));
        auto const offline_at = time::SteadyClock::now();
        state.offline.store(true, std::memory_order_release);
        EXPECT_OK(offline, "the CPU goes offline");
        EXPECT_TRUE(offline_at < state.slept_at + SLEEP_FOR,
                    "while the thread sleeps there, its timer on the CPU's queue");
        EXPECT_TRUE(
            !Cpu::is_online(target) && !task::Scheduler::peek_active_mask().test(target) &&
                IdlePowerThread::Current::get(target).state() == IdlePowerThread::State::Offline &&
                IdlePowerThread::Current::get(target).has_halted(),
            "and is neither online nor active, and its idle thread says Offline and halted");

        EXPECT_TRUE(join(threads, sleeper) &&
                        state.woke_on.load(std::memory_order_relaxed) != target &&
                        state.woke_at - state.slept_at >= SLEEP_FOR &&
                        state.woke_at - state.slept_at < SLEEP_FOR + WAKE_LATE_BY,
                    "the thread asleep there wakes on time, elsewhere");

        // Each spinner on its own: one left queued on the offline CPU makes
        // no progress, however much the others make. A spinner waits for its
        // turn behind the others on its CPU, and with three on one CPU that is
        // two slices, and four if a discipline lets each run two in a row: more
        // than OFFLINE_FOR, and no CPU is idle while the offline one is away
        // (every survivor runs spinners, so none takes a thread from another),
        // so the ones that have to share are the same throughout. The test
        // therefore waits for every spinner to move, as long as LOST_AFTER: a
        // stranded one is the one that never does.
        u64 rounds_before[MAX_SPINNERS];
        for (usize i = 0; i < state.num_spinners; ++i) {
            rounds_before[i] = state.spinners[i].rounds.load(std::memory_order_relaxed);
        }
        auto _ = Thread::Current::sleep_for(OFFLINE_FOR, task::Interruptible::No);
        auto const all_went_on = poll_until([&state, &rounds_before] {
            for (usize i = 0; i < state.num_spinners; ++i) {
                if (state.spinners[i].rounds.load(std::memory_order_relaxed) <= rounds_before[i]) {
                    return false;
                }
            }
            return true;
        });
        auto ran_there = false;
        for (usize i = 0; i < state.num_spinners; ++i) {
            ran_there |= state.spinners[i].ran_there_offline.load(std::memory_order_relaxed);
        }
        EXPECT_TRUE(!ran_there, "no spinner runs on it while it is offline");
        EXPECT_TRUE(all_went_on, "and every spinner goes on elsewhere");

        std::atomic<u32> answered{0};
        IpiService::sync_exec(cpu_possible_mask(), count_task, &answered);
        EXPECT_EQ(answered.load(std::memory_order_relaxed),
                  static_cast<u32>(Cpu::online_mask().count()),
                  "a sync_exec() over every possible CPU returns, answered by the online ones");

        state.offline.store(false, std::memory_order_release);
        auto const online = task::bring_cpu_online(target);
        EXPECT_OK(online, "the CPU comes back");
        if (online != Status::Ok) {
            return false;
        }
        EXPECT_TRUE(Cpu::is_online(target) && task::Scheduler::peek_active_mask().test(target) &&
                        IdlePowerThread::Current::get(target).state() ==
                            IdlePowerThread::State::Running,
                    "and is online and active again");

        check_runs_there(state);
        return true;
    }

    /// The mover's record: when it last ran on the target, and when and where
    /// it first ran anywhere else.
    struct Mover {
        CpuNum target = INVALID_CPU_NUM;
        std::atomic<bool> on_target{false};
        TimePoint<> last_on_target;
        TimePoint<> first_elsewhere;
        std::atomic<CpuNum> elsewhere{INVALID_CPU_NUM};
    };
    Mover MOVER;

    /// Spins on the target until it finds itself on another CPU. The CPU and
    /// the time are read with interrupts off, so in one instant.
    auto mover_routine(void *const arg) -> i32 {
        auto &mover = *static_cast<Mover *>(arg);
        for (;;) {
            arch::AutoInterruptDisabler const no_interrupts;
            auto const cpu = Cpu::id();
            auto const now = time::SteadyClock::now();
            if (cpu == mover.target) {
                mover.last_on_target = now;
                mover.on_target.store(true, std::memory_order_release);
                continue;
            }
            mover.first_elsewhere = now;
            mover.elsewhere.store(cpu, std::memory_order_release);
            return 0;
        }
    }

    /// How long a thread moved off a CPU going offline may wait to run on the
    /// idle CPU it is moved to. That CPU is woken by the move, so the wait is
    /// an IPI and the rest of the offline; left to its next interrupt, it
    /// would be up to a second, its lockup heartbeat's period.
    constexpr auto MOVED_RUNS_WITHIN = Milliseconds(50);

    /// A thread running on the target, free to run on one other CPU, which is
    /// idle, is moved there as the target goes offline (Scheduler::deactivate()).
    /// With no tick, an idle CPU sleeps until something wakes
    /// it, so the move has to.
    auto check_moved_to_idle(CpuNum const target) -> void {
        auto helper = INVALID_CPU_NUM;
        Cpu::online_mask().for_each([&helper, target](CpuNum const cpu) {
            if (cpu != target && cpu != time::ClockSource::Default::cpunum() && cpu != Cpu::id()) {
                helper = cpu;
            }
        });
        if (helper == INVALID_CPU_NUM) {
            log::info("hotplug: the move to an idle CPU is skipped -- no CPU to spare");
            return;
        }

        MOVER.target = target;
        MOVER.on_target.store(false, std::memory_order_relaxed);
        MOVER.elsewhere.store(INVALID_CPU_NUM, std::memory_order_relaxed);
        Thread *mover = nullptr;
        // It ends once it runs elsewhere.
        ktest::ThreadGroup threads{[&] { mover->set_cpu_affinity_hard(CpuMask::of(helper)); }};
        mover = start(threads, "hotplug.test/move", mover_routine, &MOVER, target);
        auto const there = mover != nullptr && poll_until([] {
                               return MOVER.on_target.load(std::memory_order_acquire);
                           });
        EXPECT_TRUE(there, "a thread runs on the CPU, free to move to one idle CPU");
        if (!there) {
            return;
        }
        mover->set_cpu_affinity_hard(CpuMask::of(target) | CpuMask::of(helper));

        auto const offline = task::take_cpu_offline(target, deadline_after(LOST_AFTER));
        auto const moved =
            offline == Status::Ok && poll_until([] {
                return MOVER.elsewhere.load(std::memory_order_acquire) != INVALID_CPU_NUM;
            });
        auto waited = Duration{};
        if (moved) {
            waited = MOVER.first_elsewhere - MOVER.last_on_target;
            log::info("hotplug: moved to CPU {}, off the CPU for {} us",
                      MOVER.elsewhere.load(std::memory_order_relaxed), waited.count() / 1000);
        }
        EXPECT_TRUE(moved && MOVER.elsewhere.load(std::memory_order_relaxed) == helper &&
                        waited <= MOVED_RUNS_WITHIN,
                    "the CPU goes offline, and the thread runs on the idle CPU at once");
        EXPECT_TRUE(join(threads, mover), "the moved thread is joined");
        EXPECT_OK(task::bring_cpu_online(target), "the CPU comes back");
    }

    /// A sampling session across a CPU going offline: stopped while the CPU
    /// is away and started again as soon as it is back. The period is the
    /// longest there is, so that none of the session's timers fires in
    /// between, which is checked. The CPU's
    /// timer is cancelled as the CPU leaves (sampler::Session::on_cpu_offline()); had
    /// it moved with the CPU's queue, the stop would not reach it, an offline
    /// CPU being no target of its IPI, and the second start would find it
    /// still queued on the CPU that took it, which Timer::activate() asserts.
    auto check_sampler(CpuNum const target) -> void {
        constexpr auto CONFIG = SamplerConfig{
            .period = SAMPLER_MAX_PERIOD,
            .buffer_size = sizeof(SamplerRecord),
            .targets = SamplerTargets::Kernel,
            .reserved = 0,
        };
        object::KernelHandle<object::SamplerDispatcher> session;
        auto rights = Rights::None;
        auto const made = object::SamplerDispatcher::create(CONFIG, &session, &rights);
        if (made == Status::AlreadyExists) {
            log::info("hotplug: the sampler check is skipped -- another session holds the "
                      "claim");
            return;
        }
        auto const started_at = time::SteadyClock::now();
        auto const started = made == Status::Ok && session.dispatcher()->start() == Status::Ok;
        EXPECT_TRUE(started, "a sampling session starts");
        if (!started) {
            return;
        }
        EXPECT_OK(task::take_cpu_offline(target, deadline_after(LOST_AFTER)),
                  "the CPU goes offline while it samples");
        EXPECT_OK(session.dispatcher()->stop(), "the session stops while the CPU is away");
        EXPECT_OK(task::bring_cpu_online(target), "the CPU comes back");
        EXPECT_TRUE(time::SteadyClock::now() - started_at < Nanoseconds(SAMPLER_MAX_PERIOD),
                    "all within one period, before any of its timers fired");
        EXPECT_TRUE(session.dispatcher()->start() == Status::Ok &&
                        session.dispatcher()->stop() == Status::Ok,
                    "and the session starts again at once, arming the CPU, and stops");
    }

    /// How long a transition is given in the checks that make it miss.
    constexpr auto WITHDRAW_AFTER = Milliseconds(50);

    /// The blocker's record: whether it holds the target, and when to let go.
    struct Blocker {
        std::atomic<bool> holding{false};
        std::atomic<bool> release{false};
    };
    Blocker BLOCKER;

    /// Pinned to the target, it holds it with preemption off until released:
    /// nothing else runs there meanwhile, the idle thread included.
    auto blocker_routine(void *const arg) -> i32 {
        auto &blocker = *static_cast<Blocker *>(arg);
        task::AutoPreemptDisabler const no_preemption;
        blocker.holding.store(true, std::memory_order_release);
        while (!blocker.release.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    /// A CPU asked to go offline whose idle thread cannot run before the
    /// deadline: the transition is withdrawn, and the CPU goes on as it was
    /// (IdlePowerThread::transition()). Asked of the idle thread directly, under
    /// the hotplug lock, as take_cpu_offline() asks it: through
    /// take_cpu_offline() the blocker would hold up the Dpc workers' stop
    /// first, and the transition would not be asked for at all.
    auto check_offline_withdrawn(State &state) -> void {
        auto const target = state.target;
        BLOCKER.holding.store(false, std::memory_order_relaxed);
        BLOCKER.release.store(false, std::memory_order_relaxed);
        ktest::ThreadGroup threads{[] { BLOCKER.release.store(true, std::memory_order_release); }};
        auto *const blocker = start(threads, "hotplug.test/block", blocker_routine, &BLOCKER,
                                    ustl::Option<CpuNum>(target));
        auto const holding = blocker != nullptr && poll_until([] {
                                 return BLOCKER.holding.load(std::memory_order_acquire);
                             });
        EXPECT_TRUE(holding, "a thread holds the CPU with preemption off");
        if (!holding) {
            return;
        }

        auto &idler = IdlePowerThread::Current::get(target);
        auto asked = Status::Ok;
        {
            Guard<sync::Mutex> guard{task::cpu_hotplug_lock()};
            asked =
                idler.transition(IdlePowerThread::State::Offline, deadline_after(WITHDRAW_AFTER));
        }
        EXPECT_TRUE(asked == Status::TimeOut, "asked to go offline, the CPU misses the deadline");
        EXPECT_TRUE(idler.state() == IdlePowerThread::State::Running &&
                        !idler.has_pending_transition() && Cpu::is_online(target) &&
                        task::Scheduler::peek_active_mask().test(target),
                    "and the transition is withdrawn: online, active, and asked nothing");

        threads.finish();
        check_runs_there(state);
    }

    /// A start whose deadline has passed by the time the start-up IPIs are
    /// sent: it is withdrawn while the CPU is on its way in. The CPU arrives,
    /// finds nothing asked of it, and halts again (IdlePowerThread::come_back());
    /// it stays offline, and a second start brings it back.
    auto check_start_withdrawn(State &state) -> void {
        auto const target = state.target;
        auto const offline = task::take_cpu_offline(target, deadline_after(LOST_AFTER));
        EXPECT_OK(offline, "the CPU goes offline");
        if (offline != Status::Ok) {
            return;
        }

        auto &idler = IdlePowerThread::Current::get(target);
        auto started = Status::Ok;
        {
            Guard<sync::Mutex> guard{task::cpu_hotplug_lock()};
            started = idler.transition(IdlePowerThread::State::Running,
                                       time::Deadline::at(time::SteadyClock::now()));
        }
        if (started == Status::Ok) {
            // The CPU claimed its return before the withdrawal was tried,
            // which takes this thread being held up between the start-up
            // IPIs and the next few instructions. Put back as
            // bring_cpu_online() would have.
            log::info("hotplug: the CPU arrived before its start could be withdrawn; that "
                      "case is not made");
            DpcRunner::start_workers(target);
            return;
        }
        EXPECT_TRUE(started == Status::TimeOut,
                    "started with its deadline already passed, the CPU misses it");
        EXPECT_TRUE(poll_until([&idler] { return idler.has_halted(); }),
                    "and, arriving late, halts again");
        EXPECT_TRUE(!Cpu::is_online(target) && !task::Scheduler::peek_active_mask().test(target) &&
                        idler.state() == IdlePowerThread::State::Offline,
                    "and stays offline");
        auto const online = task::bring_cpu_online(target);
        EXPECT_OK(online, "a second start brings it back");
        if (online != Status::Ok) {
            return;
        }
        check_runs_there(state);
    }

    /// The highest online CPU but the boot CPU, which cannot go offline;
    /// INVALID_CPU_NUM when there is none.
    auto pick_target() -> CpuNum {
        auto target = INVALID_CPU_NUM;
        Cpu::online_mask().for_each([&target](CpuNum const cpu) {
            if (cpu != time::ClockSource::Default::cpunum()) {
                target = cpu;
            }
        });
        return target;
    }

    KTEST(Hotplug, TakesACpuOfflineAndBringsItBackTwice) {
        auto const target = pick_target();
        if (target == INVALID_CPU_NUM) {
            KTEST_SKIP("no CPU but the boot CPU, nothing to take offline");
        }

#ifndef CONFIG_CPU_HOTPLUG
        EXPECT_TRUE(task::take_cpu_offline(target, deadline_after(LOST_AFTER)) ==
                            Status::NotSupported &&
                        task::bring_cpu_online(target) == Status::NotSupported,
                    "without CPU hotplug built in, both answer NotSupported");
        return;
#endif
        EXPECT_TRUE(task::take_cpu_offline(MAX_CPU, deadline_after(LOST_AFTER)) == Status::InvArgs,
                    "a CPU that is not possible is InvArgs");
        EXPECT_TRUE(task::take_cpu_offline(time::ClockSource::Default::cpunum(),
                                           deadline_after(LOST_AFTER)) == Status::NotSupported,
                    "the boot CPU is NotSupported");
        EXPECT_TRUE(task::bring_cpu_online(target) == Status::BadState,
                    "bringing back a CPU that is online is BadState");

        auto state = ustl::Box<State>::adopt(new (mm::ALLOC_KERNEL) State());
        ASSERT_TRUE(state != nullptr, "allocate the test's state");
        state->target = target;
        state->num_spinners = SPINNERS_PER_CPU * Cpu::online_mask().count();
        ktest::ThreadGroup spinners{[&] { state->stop.store(true, std::memory_order_release); }};
        auto spawned = true;
        for (usize i = 0; i < state->num_spinners; ++i) {
            SPINNER_ARGS[i] = SpinnerArg{state.as_ptr_mut(), &state->spinners[i]};
            spawned &= start(spinners, "hotplug.test/spin", spinner_routine, &SPINNER_ARGS[i],
                             ustl::NONE) != nullptr;
        }
        EXPECT_TRUE(spawned, "spinners start on every CPU");
        auto _ = Thread::Current::sleep_for(OFFLINE_FOR, task::Interruptible::No);
        auto some_there = false;
        for (usize i = 0; i < state->num_spinners; ++i) {
            some_there |= state->spinners[i].ran_there.load(std::memory_order_relaxed);
        }
        EXPECT_TRUE(some_there, "some of them on the CPU to be taken offline");

        auto back = round_trip(*state, 1);
        if (back) {
            back = round_trip(*state, 2);
        }

        spinners.finish();
        // With nothing else running: the CPU moved to has to be idle, and the
        // offline and back fit in one sampling period.
        if (back) {
            check_moved_to_idle(target);
            check_sampler(target);
            check_offline_withdrawn(*state);
            check_start_withdrawn(*state);
        }
    }

    /// Brings a CPU back that is offline when the scope ends.
    class BackOnline {
      public:
        explicit BackOnline(CpuNum const cpu) : m_cpu(cpu) {}
        BackOnline(BackOnline const &) = delete;
        auto operator=(BackOnline const &) -> BackOnline & = delete;
        ~BackOnline() {
            if (!Cpu::is_online(m_cpu)) {
                EXPECT_OK(task::bring_cpu_online(m_cpu), "the CPU is back for the next test");
            }
        }

      private:
        CpuNum m_cpu;
    };

    /// A CPU that is never online for a whole heartbeat period still beats
    /// each time it comes back, so the checks that find it online do not add
    /// up to a lockup. Read while the CPU is offline, the count stands still.
    KTEST(Hotplug, ComingBackIsAHeartbeat) {
        constexpr auto ROUNDS = u32{3};
#ifndef CONFIG_CPU_HOTPLUG
        KTEST_SKIP("CPU hotplug is not built in");
#endif
        auto const target = pick_target();
        if (target == INVALID_CPU_NUM) {
            KTEST_SKIP("no CPU but the boot CPU, nothing to take offline");
        }
        if (lockup_detector::heartbeat(target) == 0) {
            KTEST_SKIP("the lockup detector is off");
        }

        BackOnline const back_online{target};
        for (u32 round = 0; round < ROUNDS; ++round) {
            ASSERT_OK(task::take_cpu_offline(target, deadline_after(LOST_AFTER)),
                      "the CPU goes offline");
            auto const away = lockup_detector::heartbeat(target);
            ASSERT_OK(task::bring_cpu_online(target), "the CPU comes back");
            EXPECT_TRUE(lockup_detector::heartbeat(target) > away,
                        "and has had a heartbeat by the time it is back");
        }
    }

    /// A Dpc that holds its worker until told to let go.
    struct SlowDpc {
        std::atomic<bool> entered{false};
        std::atomic<bool> let_go{false};
        Dpc dpc{&SlowDpc::run, this};

        static auto run(Dpc *const dpc) -> void {
            auto &self = *dpc->arg<SlowDpc>();
            self.entered.store(true, std::memory_order_release);
            while (!self.let_go.load(std::memory_order_acquire)) {
                auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
        }
    };

    /// Enqueues |dpc| at |level|, on the CPU this thread is pinned to.
    struct Enqueue {
        Dpc *dpc;
        DpcRunner::Level level;

        static auto run(void *const arg) -> i32 {
            auto const &self = *static_cast<Enqueue const *>(arg);
            return DpcRunner::enqueue(*self.dpc, self.level) == Status::Ok ? 0 : 1;
        }

        static auto on(CpuNum const cpu, Dpc &dpc, DpcRunner::Level const level) -> void {
            auto arg = Enqueue{&dpc, level};
            ktest::ThreadGroup threads;
            EXPECT_NONNULL(start(threads, "hotplug.test/enqueue", run, &arg, cpu));
        }
    };

    KTEST(Hotplug, AStopThatTimesOutLeavesEveryWorkerServing) {
#ifndef CONFIG_CPU_HOTPLUG
        KTEST_SKIP("CPU hotplug is not built in");
#endif
        using Level = DpcRunner::Level;
        constexpr Level LEVELS[] = {Level::Low, Level::Normal, Level::High};
        auto const target = pick_target();
        if (target == INVALID_CPU_NUM) {
            KTEST_SKIP("no CPU but the boot CPU, nothing to take offline");
        }

        for (auto const held: LEVELS) {
            static SlowDpc SLOW;
            auto _ = DpcRunner::cancel_sync(SLOW.dpc);
            SLOW.entered.store(false, std::memory_order_relaxed);
            SLOW.let_go.store(false, std::memory_order_relaxed);
            Enqueue::on(target, SLOW.dpc, held);
            EXPECT_TRUE(poll_until([] { return SLOW.entered.load(std::memory_order_acquire); }),
                        "a Dpc holds one of its workers");
            EXPECT_TRUE(task::take_cpu_offline(target, deadline_after(WITHDRAW_AFTER)) ==
                            Status::TimeOut,
                        "which it does not leave in time");
            EXPECT_TRUE(Cpu::is_online(target), "the CPU stays");
            SLOW.let_go.store(true, std::memory_order_release);

            for (auto const level: LEVELS) {
                static std::atomic<u32> RUNS;
                static Dpc PROBE{[](Dpc *) { RUNS.fetch_add(1, std::memory_order_release); }};
                auto _ = DpcRunner::cancel_sync(PROBE);
                RUNS.store(0, std::memory_order_relaxed);
                Enqueue::on(target, PROBE, level);
                ASSERT_TRUE(poll_until([] { return RUNS.load(std::memory_order_acquire) == 1; }),
                            "a Dpc of level {} runs there, after one of level {} held up the stop",
                            static_cast<u32>(level), static_cast<u32>(held));
            }
        }
        EXPECT_OK(task::take_cpu_offline(target, deadline_after(LOST_AFTER)), "then it goes");
        EXPECT_OK(task::bring_cpu_online(target), "and comes back");
    }

    /// The hook below: how often each half ran, and what the online half answers next.
    struct FailingHook {
        static inline std::atomic<u32> ONLINE{0};
        static inline std::atomic<u32> OFFLINE{0};
        static inline std::atomic<Status> ANSWER{Status::Ok};

        static auto online() -> Status {
            ONLINE.fetch_add(1, std::memory_order_relaxed);
            return ANSWER.load(std::memory_order_relaxed);
        }
        static auto offline() -> void {
            OFFLINE.fetch_add(1, std::memory_order_relaxed);
        }
    };
    /// Above it is only the mailbox, below it the tick: one level that has not come up when it
    /// fails, and one that has.
    CPU_HOTPLUG_HOOK(TestFails, ::ours::CpuHotplugLevel::Timers, &FailingHook::offline,
                     &FailingHook::online)
    /// One that comes up before every other.
    struct FirstHook {
        static inline std::atomic<i32> UP{1};
    };
    CPU_HOTPLUG_HOOK(
        TestFirst, ::ours::CpuHotplugLevel::AddressSpace,
        [] { FirstHook::UP.fetch_sub(1, std::memory_order_relaxed); },
        [] {
            FirstHook::UP.fetch_add(1, std::memory_order_relaxed);
            return Status::Ok;
        })

    KTEST(Hotplug, AHookThatFailsKeepsTheCpuOffline) {
#ifndef CONFIG_CPU_HOTPLUG
        KTEST_SKIP("CPU hotplug is not built in");
#endif
        auto const target = pick_target();
        if (target == INVALID_CPU_NUM) {
            KTEST_SKIP("no CPU but the boot CPU, nothing to take offline");
        }

        ASSERT_OK(task::take_cpu_offline(target, deadline_after(LOST_AFTER)));
        BackOnline const back_online{target};
        EXPECT_EQ(FirstHook::UP.load(std::memory_order_relaxed), 0);
        // TimeOut too: it is the hook's answer here, not a start that was withdrawn.
        for (auto const answer: {Status::NoResource, Status::TimeOut}) {
            auto const online = FailingHook::ONLINE.load(std::memory_order_relaxed);
            auto const offline = FailingHook::OFFLINE.load(std::memory_order_relaxed);
            FailingHook::ANSWER.store(answer, std::memory_order_relaxed);
            auto const status = task::bring_cpu_online(target);
            FailingHook::ANSWER.store(Status::Ok, std::memory_order_relaxed);

            EXPECT_TRUE(status == answer, "the caller gets what the hook answered");
            auto &idler = IdlePowerThread::Current::get(target);
            EXPECT_TRUE(!Cpu::is_online(target) &&
                            !task::Scheduler::peek_active_mask().test(target) &&
                            idler.state() == IdlePowerThread::State::Offline && idler.has_halted(),
                        "and the CPU is offline, and halted");
            EXPECT_EQ(FailingHook::ONLINE.load(std::memory_order_relaxed), online + 1);
            EXPECT_EQ(FailingHook::OFFLINE.load(std::memory_order_relaxed), offline,
                      "the hook that failed is not undone");
            EXPECT_EQ(FirstHook::UP.load(std::memory_order_relaxed), 0, "the one before it is");
        }

        ASSERT_OK(task::bring_cpu_online(target), "it comes back when nothing fails");
        EXPECT_EQ(FirstHook::UP.load(std::memory_order_relaxed), 1);
        auto state = ustl::Box<State>::adopt(new (mm::ALLOC_KERNEL) State());
        ASSERT_TRUE(state != nullptr, "allocate the test's state");
        state->target = target;
        check_runs_there(*state);
    }

    /// Keeps the calling thread on the boot CPU for as long as it lives.
    class OnBootCpu {
      public:
        OnBootCpu() {
            Thread::Current::get()->set_cpu_affinity_hard(
                CpuMask::of(time::ClockSource::Default::cpunum()));
            // A sleep, so that the wakeup places the thread there.
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        OnBootCpu(OnBootCpu const &) = delete;
        auto operator=(OnBootCpu const &) -> OnBootCpu & = delete;
        ~OnBootCpu() {
            Thread::Current::get()->set_cpu_affinity_hard(cpu_possible_mask());
        }
    };

    /// What the threads of ARequestAsTheCpuComesBackIsAnswered share.
    struct Arrival {
        CpuNum target = INVALID_CPU_NUM;
        Thread *worker = nullptr;
        std::atomic<bool> stop{false};
        std::atomic<bool> works{false};
        std::atomic<bool> watched{false};
        std::atomic<bool> answered{false};
        std::atomic<Status> answer{Status::Ok};
    };
    Arrival ARRIVAL;

    auto work_until_stopped(void *const) -> i32 {
        while (!ARRIVAL.stop.load(std::memory_order_relaxed)) {
            ARRIVAL.works.store(true, std::memory_order_relaxed);
            arch::spin_hint();
        }
        return 0;
    }

    /// Queues the worker on the target as soon as the target takes threads, which
    /// is before its idle thread turns interrupts on. With preemption off, so as
    /// not to be away at that moment.
    auto queue_on_arrival(void *const) -> i32 {
        task::AutoPreemptDisabler const no_preemption;
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        ARRIVAL.watched.store(true, std::memory_order_release);
        while (!task::Scheduler::peek_active_mask().test(ARRIVAL.target)) {
            if (time::SteadyClock::now() >= give_up) {
                return -1;
            }
            arch::spin_hint();
        }
        auto _ = ARRIVAL.worker->resume();
        return 0;
    }

    /// Asks the target to go offline, from a thread of its own: a request that is
    /// lost is never answered, whatever its deadline.
    auto ask_offline(void *const) -> i32 {
        ARRIVAL.answer.store(task::take_cpu_offline(ARRIVAL.target, deadline_after(Seconds(1))),
                             std::memory_order_relaxed);
        ARRIVAL.answered.store(true, std::memory_order_release);
        return 0;
    }

    KTEST(Hotplug, ARequestAsTheCpuComesBackIsAnswered) {
        constexpr auto ROUNDS = u32{3};
#ifndef CONFIG_CPU_HOTPLUG
        KTEST_SKIP("CPU hotplug is not built in");
#endif
        // The thread that watches holds its CPU, so this one keeps to another.
        OnBootCpu const on_boot_cpu;
        auto const target = pick_target();
        auto watcher_cpu = INVALID_CPU_NUM;
        Cpu::online_mask().for_each([&watcher_cpu, target](CpuNum const cpu) {
            if (cpu != target && cpu != time::ClockSource::Default::cpunum()) {
                watcher_cpu = cpu;
            }
        });
        if (watcher_cpu == INVALID_CPU_NUM) {
            KTEST_SKIP("needs two CPUs besides the boot CPU");
        }

        for (u32 round = 0; round < ROUNDS; ++round) {
            ARRIVAL.target = target;
            ARRIVAL.stop.store(false, std::memory_order_relaxed);
            ARRIVAL.works.store(false, std::memory_order_relaxed);
            ARRIVAL.watched.store(false, std::memory_order_relaxed);
            ARRIVAL.answered.store(false, std::memory_order_relaxed);
            // In this order: the thread pinned to the CPU ends only once the CPU
            // is back, and the CPU is not touched while the other two work on it.
            ktest::ThreadGroup workers{[] { ARRIVAL.stop.store(true, std::memory_order_relaxed); }};
            BackOnline const back_online{target};
            ktest::ThreadGroup helpers;
            ARRIVAL.worker = workers.spawn("hotplug.test/work", work_until_stopped, nullptr,
                                           task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(ARRIVAL.worker, "spawn the thread to be queued");
            ARRIVAL.worker->set_cpu_affinity_hard(CpuMask::of(target));

            ASSERT_OK(task::take_cpu_offline(target, deadline_after(LOST_AFTER)),
                      "the CPU goes offline");
            auto *const watcher = start(helpers, "hotplug.test/watch", queue_on_arrival, nullptr,
                                        ustl::Option<CpuNum>(watcher_cpu));
            ASSERT_TRUE(poll_until([] { return ARRIVAL.watched.load(std::memory_order_acquire); }),
                        "a thread watches for the CPU");
            ASSERT_OK(task::bring_cpu_online(target), "the CPU comes back");
            ASSERT_TRUE(join(helpers, watcher), "the watching thread is joined");
            ASSERT_TRUE(poll_until([] { return ARRIVAL.works.load(std::memory_order_relaxed); }),
                        "the CPU runs what was queued as it came back");

            auto *const asker = start(helpers, "hotplug.test/ask", ask_offline, nullptr,
                                      ustl::Option<CpuNum>(watcher_cpu));
            auto const answered =
                poll_until([] { return ARRIVAL.answered.load(std::memory_order_acquire); });
            ARRIVAL.stop.store(true, std::memory_order_relaxed);
            ASSERT_TRUE(answered, "a request to go offline is answered");
            ASSERT_TRUE(join(helpers, asker), "the asking thread is joined");
            ASSERT_OK(ARRIVAL.answer.load(std::memory_order_relaxed),
                      "and the CPU goes offline, its thread left in the queue");
            ASSERT_OK(task::bring_cpu_online(target), "the CPU comes back again");
            ASSERT_TRUE(join(workers, ARRIVAL.worker), "and the thread left there runs to its end");
        }
    }
} // namespace
} // namespace ours
