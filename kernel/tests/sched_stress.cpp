/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// SchedStress.Mixed: several of the scheduler's events at once. Worker threads
// each draw a sequence of actions from a seeded generator: run for a while,
// sleep, wait on a semaphore of their own with a deadline, post to a peer's,
// bump a counter under a Mutex, the same while holding an outer Mutex, give a
// peer another priority, whatever that peer holds or waits for, yield, suspend a
// peer and resume it, and run a short-lived thread of their own: one that ends
// and is joined, one that is detached, or one that is killed where it blocks or
// while suspended. Most workers start queued on one CPU and are then let go, so
// the other CPUs steal; every fourth is confined to the boot CPU and one other.
// Meanwhile the test thread takes the other CPUs offline and brings them back,
// one after another.
//
// The verdict is six invariants and, so that a run that did nothing cannot
// pass, a count of each event:
//   - every worker ends in time, and every unit posted is taken or still
//     banked, so no wake was lost;
//   - no worker runs on a CPU that its affinity forbids or that is not online,
//     and an offline CPU is left holding no thread;
//   - each Mutex's counter equals its takes;
//   - a worker's weight is its own plus what it inherits, a waiter has added to
//     the Mutex it waits for what it weighs, and a worker that holds none
//     inherits nothing;
//   - every short-lived thread ends, with the code its way of ending calls for,
//     and a detached one gets to run;
//   - once the workers are joined, no CPU is left holding a thread.
//
// Run options: `seed=<n>` repeats the workers' sequences of actions, though not
// how they interleave; `n=<actions>` sets how many each draws.
//
// Why an in-kernel test: every event here is the scheduler's.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/ipi_service.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/semaphore.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/balancer.hpp>
#include <ours/task/cpu_hotplug.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_domains.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/clock_source.hpp>

#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <ktest/run_plan.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using task::AutoPreemptDisabler;
    using task::Scheduler;
    using task::SchedulerTestAccess;
    using task::StealPolicy;
    using task::Thread;

    constexpr usize MAX_WORKERS = 32;
    constexpr usize WORKERS_PER_CPU = 4;
    /// One worker in this many is confined to the boot CPU and one other.
    constexpr usize CONFINED_EVERY = 4;
    constexpr usize DEFAULT_ACTIONS = 1000;

    /// How long the workers have to end, all together, and how long a CPU has
    /// to be seen empty once they have.
    constexpr auto STUCK_AFTER = Seconds(30);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// How long one CPU is given to go offline.
    constexpr auto OFFLINE_WITHIN = Seconds(5);

    /// The longest run, sleep and wait an action asks for.
    constexpr u64 MAX_RUN_US = 200;
    constexpr u64 MAX_SLEEP_US = 500;
    constexpr u64 MAX_WAIT_US = 1000;
    /// The longest a CPU is left offline, and left online before the next goes.
    constexpr u64 MAX_DOWN_US = 2000;
    constexpr u64 MAX_UP_US = 2000;

    /// How long a thread to be killed blocks for a kill that does not come.
    constexpr auto KILL_WITHIN = Seconds(5);
    /// One action in this many suspends a peer or makes a thread.
    constexpr u64 RARE_ONE_IN = 16;

    /// What a short-lived thread returns. Exiting from do_suspend() gives 0.
    constexpr i32 EXIT_BY_SIGNAL = 0;
    constexpr i32 EXIT_DONE = 1;
    constexpr i32 EXIT_KILLED = 2;
    constexpr i32 EXIT_UNKILLED = 3;

    static_assert(MAX_CPU <= 32, "a set of CPUs is a u32 here");

    struct State;

    struct Worker {
        State *state = nullptr;
        usize index = 0;
        /// Whether it is kept to |affinity| for good, and is never let go.
        bool confined = false;
        CpuMask affinity;
        u64 random = 0;
        sync::Semaphore wake;
        /// The CPUs it was seen on, one bit each.
        std::atomic<u32> cpus_seen{0};
        /// Set before any worker is let go, and valid until the joins.
        Thread *thread = nullptr;
        /// Whether it is on its way into a Mutex, where it may block.
        std::atomic<bool> at_mutex{false};
        std::atomic<bool> done{false};
    };

    /// What the workers share. On the heap, and freed only once every one is
    /// joined.
    struct State {
        lockdep::Lock<sync::Mutex> mutex{lockdep::lock_class<struct SchedStressLock>()};
        /// Guarded by |mutex|, and not atomic, so that two holders lose a bump.
        usize counter = 0;
        /// Taken before |mutex|, never after it: what waits here waits, through
        /// the holder, for whoever holds |mutex|.
        lockdep::Lock<sync::Mutex> outer{lockdep::lock_class<struct SchedStressOuterLock>()};
        /// Guarded by |outer|, as |counter| is by |mutex|.
        usize nested = 0;

        usize num_workers = 0;
        usize actions = 0;
        /// Where the workers that are let go start.
        CpuNum home = INVALID_CPU_NUM;
        /// Set just before their affinity is widened.
        std::atomic<bool> released{false};

        std::atomic<usize> takes{0};
        std::atomic<usize> contended{0};
        std::atomic<usize> posts{0};
        /// Units taken by a wait, at once or after blocking.
        std::atomic<usize> units_taken{0};
        /// Waits that blocked and were posted, and that reached their deadline.
        std::atomic<usize> woken{0};
        std::atomic<usize> timed_out{0};
        std::atomic<usize> sleeps{0};
        std::atomic<usize> misplaced{0};
        std::atomic<usize> finished{0};
        std::atomic<usize> nests{0};
        std::atomic<usize> changes{0};
        /// Of those, the ones made to a worker that inherited, and to one
        /// blocked on a Mutex, as it stood just before.
        std::atomic<usize> changed_boosted{0};
        std::atomic<usize> changed_blocked{0};
        /// Holds that ended with the holder inheriting.
        std::atomic<usize> boosts{0};
        /// Holders of |outer| that inherited as they went for a held |mutex|.
        std::atomic<usize> chains{0};
        /// Readings of a profile that did not add up.
        std::atomic<usize> misweighed{0};
        /// Workers that inherited while they held no Mutex.
        std::atomic<usize> leaked{0};

        std::atomic<usize> yields{0};
        /// Yields to a peer that was queued where the worker ran, and took.
        std::atomic<usize> yielded_to{0};
        /// Suspended peers that were seen stopped before they were resumed.
        std::atomic<usize> stopped{0};
        /// Waits and sleeps of workers that a suspend ended.
        std::atomic<usize> interrupted{0};
        /// Short-lived threads that were joined, and of those the ones killed,
        /// and killed after they were seen suspended.
        std::atomic<usize> joined{0};
        std::atomic<usize> killed{0};
        std::atomic<usize> killed_suspended{0};
        std::atomic<usize> detached{0};
        std::atomic<usize> detached_done{0};
        /// Short-lived threads that could not be made, or ended the wrong way.
        std::atomic<usize> not_spawned{0};
        std::atomic<usize> bad_exits{0};

        Worker workers[MAX_WORKERS];
    };

    auto deadline_after(Duration const delta) -> time::Deadline {
        return time::Deadline::at(time::SteadyClock::now() + delta);
    }

    /// Records the CPU |worker| is on, and counts it if it may not be there.
    auto check_cpu(Worker &worker) -> void {
        AutoPreemptDisabler const no_preemption;
        auto &state = *worker.state;
        auto const cpu = Cpu::id();
        worker.cpus_seen.fetch_or(u32{1} << cpu, std::memory_order_relaxed);

        auto allowed = Cpu::online_mask().test(cpu);
        if (worker.confined) {
            allowed &= worker.affinity.test(cpu);
        } else if (!state.released.load(std::memory_order_acquire)) {
            allowed &= cpu == state.home;
        }
        if (!allowed) {
            state.misplaced.fetch_add(1, std::memory_order_relaxed);
        }
    }

    auto run_for(Duration const duration) -> void {
        auto const until = time::SteadyClock::now() + duration;
        while (time::SteadyClock::now() < until) {
            arch::spin_hint();
        }
    }

    /// Reads |thread|'s weights, and counts them if they do not add up.
    auto check_weights(State &state, Thread &thread) -> SchedulerTestAccess::Standing {
        auto const standing = SchedulerTestAccess::standing(thread);
        if (standing.effective != standing.base + standing.inherited ||
            (standing.contribution != task::Weight{} &&
             standing.contribution != standing.effective)) {
            state.misweighed.fetch_add(1, std::memory_order_relaxed);
        }
        return standing;
    }

    auto inherits(State &state) -> bool {
        return check_weights(state, *Thread::Current::get()).inherited != task::Weight{};
    }

    auto bump_counter(Worker &worker, Duration const hold) -> void {
        auto &state = *worker.state;
        if (state.mutex.lock().holder() != nullptr) {
            state.contended.fetch_add(1, std::memory_order_relaxed);
        }
        worker.at_mutex.store(true, std::memory_order_relaxed);
        Guard guard{state.mutex};
        worker.at_mutex.store(false, std::memory_order_relaxed);

        auto const before = state.counter;
        run_for(hold);
        state.counter = before + 1;
        state.takes.fetch_add(1, std::memory_order_relaxed);
        if (inherits(state)) {
            state.boosts.fetch_add(1, std::memory_order_relaxed);
        }
    }

    auto bump_nested(Worker &worker, Duration const hold) -> void {
        auto &state = *worker.state;
        worker.at_mutex.store(true, std::memory_order_relaxed);
        Guard guard{state.outer};
        worker.at_mutex.store(false, std::memory_order_relaxed);

        auto const before = state.nested;
        run_for(hold);
        if (inherits(state) && state.mutex.lock().holder() != nullptr) {
            state.chains.fetch_add(1, std::memory_order_relaxed);
        }
        bump_counter(worker, hold);
        state.nested = before + 1;
        state.nests.fetch_add(1, std::memory_order_relaxed);
    }

    /// Gives the worker |draw| names another priority, wherever it is.
    auto reprioritize(State &state, u64 const draw) -> void {
        auto &target = state.workers[draw % state.num_workers];
        if (target.thread == nullptr) {
            return;
        }
        auto const before = check_weights(state, *target.thread);
        if (before.inherited != task::Weight{}) {
            state.changed_boosted.fetch_add(1, std::memory_order_relaxed);
        }
        if (before.parked && target.at_mutex.load(std::memory_order_relaxed)) {
            state.changed_blocked.fetch_add(1, std::memory_order_relaxed);
        }
        auto const priority = static_cast<i32>((draw >> 8) % task::NUM_PRIORITIES);
        target.thread->override_base_profile(task::BaseProfile{priority});
        state.changes.fetch_add(1, std::memory_order_relaxed);
        check_weights(state, *target.thread);
    }

    auto wait_for_post(Worker &worker, Duration const duration) -> void {
        auto &state = *worker.state;
        // A wait whose deadline has passed only polls: it tells a unit already
        // banked from one that had to wake this thread.
        if (worker.wake.wait(deadline_after(Duration::zero())) == Status::Ok) {
            state.units_taken.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        auto const status = worker.wake.wait(deadline_after(duration));
        if (status == Status::Ok) {
            state.units_taken.fetch_add(1, std::memory_order_relaxed);
            state.woken.fetch_add(1, std::memory_order_relaxed);
        } else if (status == Status::TimeOut) {
            state.timed_out.fetch_add(1, std::memory_order_relaxed);
        } else {
            state.interrupted.fetch_add(1, std::memory_order_relaxed);
        }
    }

    /// Suspends the worker |draw| names and resumes it. The resume follows from
    /// the same thread, so no worker is left suspended.
    auto suspend_peer(Worker &worker, u64 const draw) -> void {
        auto &state = *worker.state;
        auto &target = state.workers[draw % state.num_workers];
        // Nothing would resume a worker that suspended itself.
        if (&target == &worker || target.thread == nullptr) {
            return;
        }
        auto _ = target.thread->suspend();
        auto _ = Thread::Current::sleep_for(Microseconds((draw >> 8) % MAX_SLEEP_US),
                                            task::Interruptible::No);
        if (target.thread->is_state_suspend()) {
            state.stopped.fetch_add(1, std::memory_order_relaxed);
        }
        auto _ = target.thread->resume();
    }

    /// How a thread that is to be killed blocks.
    enum class Block : u8 { Sleep, Semaphore, Holding, Count };

    /// What a worker shares with the thread it is going to kill. On the
    /// worker's stack, which outlives the thread: the worker joins it.
    struct Doomed {
        State *state = nullptr;
        Block block = Block::Sleep;
        /// Never posted.
        sync::Semaphore never{};
    };

    /// Blocks, interruptibly, until it is killed. A suspend stops it where
    /// do_suspend() is called, and a kill that finds it there exits from there.
    auto doomed_routine(void *const arg) -> i32 {
        auto &doomed = *static_cast<Doomed *>(arg);
        auto &state = *doomed.state;
        auto const nap = Microseconds(MAX_SLEEP_US);
        auto const give_up = time::SteadyClock::now() + KILL_WITHIN;
        while (time::SteadyClock::now() < give_up) {
            auto status = Status::Ok;
            switch (doomed.block) {
                case Block::Semaphore:
                    status = doomed.never.wait(deadline_after(nap));
                    break;
                case Block::Holding: {
                    Guard guard{state.mutex};
                    auto const before = state.counter;
                    status = Thread::Current::sleep_for(nap, task::Interruptible::Yes);
                    state.counter = before + 1;
                    state.takes.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                case Block::Sleep:
                case Block::Count:
                    status = Thread::Current::sleep_for(nap, task::Interruptible::Yes);
                    break;
            }
            if (status == Status::InternalIrqKilled) {
                return EXIT_KILLED;
            }
            Thread::Current::do_suspend();
        }
        return EXIT_UNKILLED;
    }

    /// Runs a little, gives the CPU up, and takes the Mutex.
    auto brief_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        run_for(Microseconds(MAX_RUN_US / 2));
        Thread::Current::yield();
        Guard guard{state.mutex};
        state.counter += 1;
        state.takes.fetch_add(1, std::memory_order_relaxed);
        return EXIT_DONE;
    }

    /// Nothing may follow the count: the state is freed once all have counted.
    auto detached_routine(void *const arg) -> i32 {
        auto &state = *static_cast<State *>(arg);
        Thread::Current::yield();
        state.detached_done.fetch_add(1, std::memory_order_release);
        return EXIT_DONE;
    }

    /// Joins |thread|, and counts it if it did not end with |expected| or, for
    /// a killed one, with |or_else|.
    auto join_child(State &state, Thread &thread, i32 const expected, i32 const or_else) -> void {
        i32 code = -1;
        // No deadline: what the thread uses is on this stack. A thread that
        // never ends shows as a worker that does not.
        if (thread.join(&code, time::Deadline::infinite()) != Status::Ok ||
            (code != expected && code != or_else)) {
            state.bad_exits.fetch_add(1, std::memory_order_relaxed);
        }
        state.joined.fetch_add(1, std::memory_order_relaxed);
    }

    auto spawn_child(State &state, Thread::StartRoutine const routine, void *const arg)
        -> Thread * {
        auto *const thread =
            Thread::spawn("sched-stress-child", routine, arg, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            state.not_spawned.fetch_add(1, std::memory_order_relaxed);
        }
        return thread;
    }

    auto run_brief_child(State &state) -> void {
        if (auto *const thread = spawn_child(state, brief_routine, &state)) {
            auto _ = thread->resume();
            join_child(state, *thread, EXIT_DONE, EXIT_DONE);
        }
    }

    auto run_detached_child(State &state) -> void {
        if (auto *const thread = spawn_child(state, detached_routine, &state)) {
            // Once it is resumed the thread frees itself, so that is the last
            // use of the pointer.
            state.detached.fetch_add(1, std::memory_order_relaxed);
            auto _ = thread->detach();
            auto _ = thread->resume();
        }
    }

    /// Kills a thread where |draw| says: before it was resumed, as it runs or
    /// blocks, or once it has suspended.
    auto run_doomed_child(State &state, u64 const draw) -> void {
        auto doomed = Doomed{.state = &state,
                             .block = static_cast<Block>(draw % static_cast<u64>(Block::Count))};
        auto *const thread = spawn_child(state, doomed_routine, &doomed);
        if (thread == nullptr) {
            return;
        }
        auto const when = (draw >> 8) % 4;
        auto const delay = Microseconds((draw >> 16) % MAX_SLEEP_US);
        auto suspended = false;
        if (when == 0) {
            auto _ = thread->kill();
        }
        auto _ = thread->resume();
        if (when != 0) {
            auto _ = Thread::Current::sleep_for(delay, task::Interruptible::No);
            if (when == 1) {
                auto _ = thread->suspend();
                auto _ =
                    Thread::Current::sleep_for(Microseconds(MAX_SLEEP_US), task::Interruptible::No);
                suspended = thread->is_state_suspend();
            }
            auto _ = thread->kill();
        }
        join_child(state, *thread, EXIT_KILLED, EXIT_BY_SIGNAL);
        state.killed.fetch_add(1, std::memory_order_relaxed);
        if (suspended) {
            state.killed_suspended.fetch_add(1, std::memory_order_relaxed);
        }
    }

    enum class Action : u8 {
        Run,
        Sleep,
        Wait,
        Post,
        Bump,
        Nest,
        Reprioritize,
        Yield,
        Suspend,
        Join,
        Detach,
        Kill,
        Count
    };

    /// The actions from Suspend on stop a peer or take a thread through its
    /// whole life, which costs many times the others. They are drawn seldom:
    /// drawn as often as the rest, they left too few workers contending for a
    /// boost or a chain to form.
    auto pick_action(u64 const draw) -> Action {
        constexpr auto FIRST_RARE = static_cast<u64>(Action::Suspend);
        constexpr auto NUM_RARE = static_cast<u64>(Action::Count) - FIRST_RARE;
        auto const rest = draw / RARE_ONE_IN;
        if (draw % RARE_ONE_IN == 0) {
            return static_cast<Action>(FIRST_RARE + rest % NUM_RARE);
        }
        return static_cast<Action>(rest % FIRST_RARE);
    }

    auto worker_routine(void *const arg) -> i32 {
        auto &worker = *static_cast<Worker *>(arg);
        auto &state = *worker.state;

        // Stays runnable until let go, so that the home CPU has a queue to be
        // stolen from.
        while (!state.released.load(std::memory_order_acquire)) {
            check_cpu(worker);
        }

        for (usize i = 0; i < state.actions; ++i) {
            // One draw an action, whatever the action does with it, so that a
            // seed gives the same sequence on every run.
            auto const draw = ktest::next_random(worker.random);
            auto const action = pick_action(draw);
            auto const amount = draw >> 16;
            switch (action) {
                case Action::Run:
                    run_for(Microseconds(amount % MAX_RUN_US));
                    break;
                case Action::Sleep: {
                    auto const status = Thread::Current::sleep_for(
                        Microseconds(amount % MAX_SLEEP_US), task::Interruptible::Yes);
                    state.sleeps.fetch_add(1, std::memory_order_relaxed);
                    if (status != Status::Ok) {
                        state.interrupted.fetch_add(1, std::memory_order_relaxed);
                    }
                    break;
                }
                case Action::Wait:
                    wait_for_post(worker, Microseconds(amount % MAX_WAIT_US));
                    break;
                case Action::Post:
                    state.posts.fetch_add(1, std::memory_order_relaxed);
                    state.workers[amount % state.num_workers].wake.post();
                    break;
                case Action::Bump:
                    bump_counter(worker, Microseconds(amount % MAX_RUN_US));
                    break;
                case Action::Nest:
                    bump_nested(worker, Microseconds(amount % MAX_RUN_US));
                    break;
                case Action::Reprioritize:
                    reprioritize(state, amount);
                    break;
                case Action::Yield:
                    // Every other one names a peer, which may be queued here,
                    // queued or running elsewhere, blocked or gone.
                    if (auto *const peer = state.workers[(amount >> 1) % state.num_workers].thread;
                        (amount & 1) != 0 && peer != nullptr) {
                        if (Thread::Current::yield_to(peer) == Status::Ok) {
                            state.yielded_to.fetch_add(1, std::memory_order_relaxed);
                        }
                    } else {
                        Thread::Current::yield();
                    }
                    state.yields.fetch_add(1, std::memory_order_relaxed);
                    break;
                case Action::Suspend:
                    suspend_peer(worker, amount);
                    break;
                case Action::Join:
                    run_brief_child(state);
                    break;
                case Action::Detach:
                    run_detached_child(state);
                    break;
                case Action::Kill:
                    run_doomed_child(state, amount);
                    break;
                case Action::Count:
                    break;
            }
            // A kernel thread is suspended where it chooses to be: here, with
            // no Mutex held and no peer left suspended by it.
            Thread::Current::do_suspend();
            check_cpu(worker);
            // It holds no Mutex here, so nothing waits for it.
            if (inherits(state)) {
                state.leaked.fetch_add(1, std::memory_order_relaxed);
            }
        }
        worker.done.store(true, std::memory_order_relaxed);
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    /// What the transitions of one run came to.
    struct Cycles {
        /// CPUs taken offline and brought back.
        usize done = 0;
        /// Of those, the ones that held a thread just before they were taken.
        usize busy = 0;
        /// Transitions that answered an error.
        usize failed = 0;
        /// Threads seen queued on a CPU while it was offline.
        usize stranded = 0;
        /// False when the kernel is built without CPU hotplug.
        bool supported = true;
    };

    /// Takes the CPUs of |cpus| but the boot CPU offline and back, in turn,
    /// until |workers| workers have ended and each has been taken once, or
    /// |deadline| passes.
    auto cycle_cpus(State &state, std::span<CpuNum const> const cpus, usize const workers,
                    u64 random, time::Deadline const &deadline) -> Cycles {
        auto const boot = time::ClockSource::Default::cpunum();
        auto cycles = Cycles{};
        for (usize next = 0; (state.finished.load(std::memory_order_acquire) < workers ||
                              cycles.done + 1 < cpus.size()) &&
                             time::SteadyClock::now() < deadline.when();
             ++next) {
            auto const cpu = cpus[next % cpus.size()];
            if (cpu == boot) {
                continue;
            }
            auto const busy = Scheduler::Current::get(cpu).num_runnable() > 0;
            auto const taken = task::take_cpu_offline(cpu, deadline_after(OFFLINE_WITHIN));
            if (taken == Status::NotSupported) {
                cycles.supported = false;
                break;
            }
            if (taken != Status::Ok) {
                log::error("schedstress: CPU {} did not go offline: {}", cpu, to_string(taken));
                cycles.failed += 1;
                break;
            }

            // Every worker may also run on the boot CPU, so none has a reason
            // to be queued here, when the CPU goes or at any time after.
            cycles.stranded += Scheduler::Current::get(cpu).num_runnable();
            auto const down = Microseconds(ktest::next_random(random) % MAX_DOWN_US);
            auto _ = Thread::Current::sleep_for(down, task::Interruptible::No);
            cycles.stranded += Scheduler::Current::get(cpu).num_runnable();

            if (auto const back = task::bring_cpu_online(cpu); back != Status::Ok) {
                log::error("schedstress: CPU {} did not come back: {}", cpu, to_string(back));
                cycles.failed += 1;
                break;
            }
            cycles.done += 1;
            cycles.busy += busy ? 1 : 0;
            auto const up = Microseconds(ktest::next_random(random) % MAX_UP_US);
            auto _ = Thread::Current::sleep_for(up, task::Interruptible::No);
        }
        return cycles;
    }

    /// Whether |cpu| holds no thread but, if it is the caller's, the caller.
    auto is_drained(CpuNum const cpu) -> bool {
        AutoPreemptDisabler const no_preemption;
        auto const expected = cpu == Cpu::id() ? usize{1} : usize{0};
        return Scheduler::Current::get(cpu).num_runnable() == expected;
    }

    /// Polls until every online CPU has been seen drained. Each is asked for
    /// once: a kernel thread with work of its own may queue there again.
    auto all_drained() -> bool {
        auto pending = Cpu::online_mask();
        auto const give_up = time::SteadyClock::now() + STUCK_AFTER;
        while (pending.any() && time::SteadyClock::now() < give_up) {
            Cpu::online_mask().for_each([&](CpuNum const cpu) {
                if (pending.test(cpu) && is_drained(cpu)) {
                    pending.reset(cpu);
                }
            });
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return pending.none();
    }

    auto total_steals() -> u64 {
        u64 total = 0;
        Cpu::online_mask().for_each(
            [&](CpuNum const cpu) { total += Scheduler::Balancer::num_steals(cpu); });
        return total;
    }

    KTEST(SchedStress, Mixed) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }
        if (!StealPolicy::enabled()) {
            KTEST_SKIP("needs work stealing, which this boot turned off");
        }

        CpuNum cpus[MAX_CPU];
        usize count = 0;
        Cpu::online_mask().for_each([&](CpuNum const cpu) { cpus[count++] = cpu; });

        auto const seed = ktest::options().get_usize(
            "seed", static_cast<usize>(time::SteadyClock::now().time_since_epoch().count()));
        auto *const state = new (mm::ALLOC_KERNEL) State{};
        ASSERT_NONNULL(state, "allocate the stress state");
        state->actions = ktest::options().get_usize("n", DEFAULT_ACTIONS);
        // The highest CPU: the test thread is most likely on the lowest.
        state->home = cpus[count - 1];
        auto const num_workers =
            count * WORKERS_PER_CPU < MAX_WORKERS ? count * WORKERS_PER_CPU : MAX_WORKERS;
        state->num_workers = num_workers;
        log::info("schedstress: seed={} n={}, {} workers on {} CPUs", seed, state->actions,
                  num_workers, count);

        auto const steals_before = total_steals();
        Thread *threads[MAX_WORKERS]{};
        auto spawned = true;
        usize num_spawned = 0;
        auto const boot = time::ClockSource::Default::cpunum();
        for (usize i = 0; i < num_workers; ++i) {
            auto &worker = state->workers[i];
            worker.state = state;
            worker.index = i;
            worker.random = seed + i;
            if (i % CONFINED_EVERY == 0) {
                worker.confined = true;
                worker.affinity =
                    CpuMask::of(boot) | CpuMask::of(cpus[(i / CONFINED_EVERY) % count]);
            }
            threads[i] =
                Thread::spawn("sched-stress", worker_routine, &worker, task::DEFAULT_PRIORITY);
            if (threads[i] == nullptr) {
                spawned = false;
                continue;
            }
            worker.thread = threads[i];
            threads[i]->set_cpu_affinity_hard(worker.confined ? worker.affinity
                                                              : CpuMask::of(state->home));
            // The thread is new, so it cannot already be running.
            auto _ = threads[i]->resume();
            num_spawned += 1;
        }

        state->released.store(true, std::memory_order_release);
        for (usize i = 0; i < num_workers; ++i) {
            if (threads[i] != nullptr && !state->workers[i].confined) {
                threads[i]->set_cpu_affinity_hard(Cpu::online_mask());
            }
        }
        // An idle CPU is halted and looks for work only when woken, as a
        // wakeup would wake it.
        for (usize i = 0; i < count; ++i) {
            if (cpus[i] != state->home) {
                IpiService::send_resched(cpus[i]);
            }
        }

        auto const deadline = deadline_after(STUCK_AFTER);
        auto const cycles =
            cycle_cpus(*state, std::span{cpus, count}, num_spawned, seed + MAX_WORKERS, deadline);
        // Workers reach into one another's Thread, which a join frees, so none
        // is joined until every one has done its last action.
        while (state->finished.load(std::memory_order_acquire) < num_spawned &&
               time::SteadyClock::now() < deadline.when()) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        auto joined = spawned;
        if (state->finished.load(std::memory_order_acquire) == num_spawned) {
            for (usize i = 0; i < num_workers; ++i) {
                joined &=
                    threads[i] == nullptr || threads[i]->join(nullptr, deadline) == Status::Ok;
            }
        } else {
            joined = false;
            for (usize i = 0; i < num_workers; ++i) {
                auto const &worker = state->workers[i];
                if (threads[i] != nullptr && !worker.done.load(std::memory_order_relaxed)) {
                    log::error("schedstress: worker {} did not end, confined {}, seen on {:#x}", i,
                               worker.confined, worker.cpus_seen.load(std::memory_order_relaxed));
                }
            }
        }
        // A worker that did not end still uses the state, so it is leaked.
        ASSERT_TRUE(joined, "every worker starts and ends in time");
        while (state->detached_done.load(std::memory_order_acquire) <
                   state->detached.load(std::memory_order_relaxed) &&
               time::SteadyClock::now() < deadline.when()) {
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        // One that has not run still uses the state, so it is leaked too.
        ASSERT_EQ(state->detached.load(std::memory_order_relaxed),
                  state->detached_done.load(std::memory_order_acquire),
                  "every detached thread ran");

        auto const steals = total_steals() - steals_before;
        usize banked = 0;
        u32 movable_cpus = 0;
        for (usize i = 0; i < num_workers; ++i) {
            banked += state->workers[i].wake.count();
            if (!state->workers[i].confined) {
                movable_cpus |= state->workers[i].cpus_seen.load(std::memory_order_relaxed);
            }
        }
        auto const counter = state->counter;
        auto const takes = state->takes.load(std::memory_order_relaxed);
        auto const contended = state->contended.load(std::memory_order_relaxed);
        auto const posts = state->posts.load(std::memory_order_relaxed);
        auto const units_taken = state->units_taken.load(std::memory_order_relaxed);
        auto const woken = state->woken.load(std::memory_order_relaxed);
        auto const timed_out = state->timed_out.load(std::memory_order_relaxed);
        auto const sleeps = state->sleeps.load(std::memory_order_relaxed);
        auto const misplaced = state->misplaced.load(std::memory_order_relaxed);
        auto const home = state->home;
        auto const nested = state->nested;
        auto const nests = state->nests.load(std::memory_order_relaxed);
        auto const changes = state->changes.load(std::memory_order_relaxed);
        auto const changed_boosted = state->changed_boosted.load(std::memory_order_relaxed);
        auto const changed_blocked = state->changed_blocked.load(std::memory_order_relaxed);
        auto const boosts = state->boosts.load(std::memory_order_relaxed);
        auto const chains = state->chains.load(std::memory_order_relaxed);
        auto const misweighed = state->misweighed.load(std::memory_order_relaxed);
        auto const leaked = state->leaked.load(std::memory_order_relaxed);
        auto const yields = state->yields.load(std::memory_order_relaxed);
        auto const yielded_to = state->yielded_to.load(std::memory_order_relaxed);
        auto const stopped = state->stopped.load(std::memory_order_relaxed);
        auto const interrupted = state->interrupted.load(std::memory_order_relaxed);
        auto const children = state->joined.load(std::memory_order_relaxed);
        auto const killed = state->killed.load(std::memory_order_relaxed);
        auto const killed_suspended = state->killed_suspended.load(std::memory_order_relaxed);
        auto const detached = state->detached.load(std::memory_order_relaxed);
        auto const not_spawned = state->not_spawned.load(std::memory_order_relaxed);
        auto const bad_exits = state->bad_exits.load(std::memory_order_relaxed);
        delete state;

        log::info("schedstress: steals {}, sleeps {}, woken {}, timed out {}, takes {} ({} "
                  "contended), posts {}",
                  steals, sleeps, woken, timed_out, takes, contended, posts);
        log::info("schedstress: {} priority changes, {} of a boosted worker, {} of a blocked one; "
                  "{} holds boosted, {} chains",
                  changes, changed_boosted, changed_blocked, boosts, chains);
        log::info("schedstress: yields {} ({} taken by a named peer), peers stopped {}, waits "
                  "interrupted {}; threads joined "
                  "{}, of them killed {} ({} while suspended), detached {}",
                  yields, yielded_to, stopped, interrupted, children, killed, killed_suspended,
                  detached);
        log::info("schedstress: {} offline cycles, {} of a CPU that held a thread", cycles.done,
                  cycles.busy);

        EXPECT_EQ(posts, units_taken + banked, "every unit posted is taken or still banked");
        EXPECT_EQ(0u, misplaced, "no worker ran where it may not");
        EXPECT_EQ(takes, counter, "no two workers held the Mutex at once");
        EXPECT_EQ(nests, nested, "no two workers held the outer Mutex at once");
        EXPECT_EQ(0u, misweighed, "every weight adds up, and a waiter has added what it weighs");
        EXPECT_EQ(0u, leaked, "a worker that holds no Mutex inherits nothing");
        EXPECT_EQ(0u, not_spawned, "every short-lived thread was made");
        EXPECT_EQ(0u, bad_exits, "a short-lived thread ends the way it was made to");
        EXPECT_TRUE(all_drained(), "no CPU is left holding a worker");

        EXPECT_TRUE(steals > 0, "a CPU took work from another");
        EXPECT_TRUE((movable_cpus & ~(u32{1} << home)) != 0, "a worker left the home CPU");
        EXPECT_TRUE(sleeps > 0, "a worker slept");
        EXPECT_TRUE(woken > 0, "a post woke a waiter");
        EXPECT_TRUE(timed_out > 0, "a wait reached its deadline");
        EXPECT_TRUE(contended > 0, "the Mutex was found held");
        EXPECT_TRUE(boosts > 0, "a holder inherited a waiter's weight");
        EXPECT_TRUE(chains > 0, "a boosted holder went for a held Mutex");
        EXPECT_TRUE(changed_boosted > 0, "a boosted worker was given another priority");
        EXPECT_TRUE(changed_blocked > 0, "a blocked worker was given another priority");
        EXPECT_TRUE(yields > 0, "a worker yielded");
        EXPECT_TRUE(yielded_to > 0, "a worker yielded to a peer");
        EXPECT_TRUE(stopped > 0, "a suspended worker stopped");
        EXPECT_TRUE(interrupted > 0, "a suspend ended a wait");
        EXPECT_TRUE(children > killed, "a short-lived thread ended by itself and was joined");
        EXPECT_TRUE(killed > 0, "a thread was killed and joined");
        EXPECT_TRUE(killed_suspended > 0, "a suspended thread was killed");
        EXPECT_TRUE(detached > 0, "a thread was detached");

        EXPECT_EQ(0u, cycles.failed, "every CPU went offline and came back");
        EXPECT_EQ(0u, cycles.stranded, "an offline CPU is left holding no thread");
        if (cycles.supported) {
            EXPECT_TRUE(cycles.done + 1 >= count, "each CPU but the boot CPU was taken offline");
            EXPECT_TRUE(cycles.busy > 0, "a CPU that held a thread was taken offline");
        }
    }
} // namespace
} // namespace ours
