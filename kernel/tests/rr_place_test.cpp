/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Under round-robin, a thread the scheduler takes out of its CPU's queue only
// to place it again goes back where it stood in the FIFO, not to the back. The
// scheduler does that in two places, both of which take the thread out with
// DequeueOptions::Save and put it back with EnqueueOptions::Restore:
//
//   RrPlace.ARePlacedThreadKeepsItsPlace: a change of the thread's profile
//   (Scheduler::on_thread_profile_changed()), under one hold of the run queue
//   lock. Before the FIFO kept the order of its stamps of arrival
//   (RrRunQueue::restore()), a boost by priority inheritance sent a waiting
//   owner behind every thread that waited.
//
//   RrPlace.APickThatWaitsKeepsThePickedThreadFirst: a reschedule that picked
//   a thread whose PI lock another CPU held (Scheduler::pick_and_lock_next_
//   thread()). It lets go of the run queue lock while it waits for the PI
//   lock, and before the stamps the thread it had picked, the head, lost its
//   turn to the next one.
//
// Four threads spin on one CPU, so one runs and three wait their turn. The
// tests read the queue under that CPU's run queue lock. A switch reorders the
// queue as well, so a trial in which the CPU's count of switches moved where
// it should not have is thrown away and made again.
//
// Why an in-kernel test: the queue is a CPU's, and the change is the
// scheduler's, under that CPU's run queue lock.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/chain_spin_lock.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours::task {
/// What the tests read of a CPU's scheduler, in one hold of its run queue
/// lock -- the threads waiting in its queue, from the head, the thread
/// running there, and how many times it has switched threads -- and the
/// reschedule they ask of it.
struct SchedulerTestAccess {
    struct Snapshot {
        static constexpr usize CAPACITY = 16;
        Thread *queued[CAPACITY]{};
        usize num_queued = 0;
        Thread *current = nullptr;
        usize switches = 0;
    };

    static auto snapshot(CpuNum const cpu) -> Snapshot {
        auto &scheduler = Scheduler::Current::get(cpu);
        Snapshot shot;
        Guard<sync::SpinLock, IrqSave> guard{scheduler.get_lock()};
        shot.switches = scheduler.m_num_switches;
        shot.current = scheduler.m_run_queue.current_thread();
        scheduler.m_run_queue.queue<Discipline::Normal>().for_each(
            [&shot](SchedulerState &ctx) -> bool {
                if (shot.num_queued == Snapshot::CAPACITY) {
                    return false;
                }
                shot.queued[shot.num_queued] = Scheduler::thread_of(ctx);
                shot.num_queued += 1;
                return true;
            });
        return shot;
    }

    static auto reschedule(CpuNum const cpu) -> void {
        Scheduler::reschedule_mask(CpuMask::of(cpu));
    }
};
} // namespace ours::task

namespace ours {
namespace {
    using task::SchedulerTestAccess;
    using task::Thread;

    constexpr CpuNum SPINNERS_CPU = 1;
    /// Where the test thread runs while a test holds a spinner's PI lock: not
    /// the spinners' CPU, whose reschedule it waits for.
    constexpr CpuNum TEST_CPU = 0;
    constexpr usize NUM_SPINNERS = 4;
    /// Trials until one sees the queue hold still where it should: a slice is
    /// 64 ms and a trial well under one, so the first nearly always does.
    constexpr usize TRIALS = 20;
    constexpr usize RAISED_PRIORITY = task::DEFAULT_PRIORITY + 8;
    static_assert(RAISED_PRIORITY <= task::HIGHEST_PRIORITY);

    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr auto STUCK_AFTER = Seconds(20);
    /// How long a held PI lock waits for the spinners' CPU to pick its thread,
    /// with interrupts off on the test's CPU.
    constexpr auto PICK_WITHIN = Milliseconds(200);

    struct Spinner {
        Thread *thread = nullptr;
        std::atomic<bool> ran{false};
        std::atomic<bool> stop{false};
        std::atomic<bool> done{false};
    };

    struct PlaceCase {
        Spinner spinner[NUM_SPINNERS];
    };

    auto spinner_routine(void *arg) -> i32 {
        auto &spinner = *static_cast<Spinner *>(arg);
        spinner.ran.store(true, std::memory_order_release);
        while (!spinner.stop.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        // Once the test sees |done| it may free |spinner|, so nothing after
        // this store reads it.
        spinner.done.store(true, std::memory_order_release);
        return 0;
    }

    auto until(std::atomic<bool> const &flag) -> bool {
        auto const give_up = time::SteadyClock::now() + STUCK_AFTER;
        while (!flag.load(std::memory_order_acquire)) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        return true;
    }

    /// Lets every spinner go, before a check fails and leaks the case, so
    /// that none is left spinning on its CPU for the rest of the boot.
    auto stop_spinners(PlaceCase &c) -> void {
        for (auto &spinner: c.spinner) {
            spinner.stop.store(true, std::memory_order_release);
        }
    }

    /// Starts the spinners of |c| on the spinners' CPU and waits until each
    /// has run. False, with them let go, if one did not start.
    auto start_spinners(PlaceCase &c) -> bool {
        for (auto &spinner: c.spinner) {
            spinner.thread =
                Thread::spawn("rr-place", spinner_routine, &spinner, task::DEFAULT_PRIORITY);
            if (spinner.thread == nullptr) {
                stop_spinners(c);
                return false;
            }
            spinner.thread->set_cpu_affinity_hard(CpuMask::of(SPINNERS_CPU));
            auto _ = spinner.thread->detach();
            auto _ = spinner.thread->resume();
        }
        for (auto const &spinner: c.spinner) {
            if (!until(spinner.ran)) {
                stop_spinners(c);
                return false;
            }
        }
        return true;
    }

    /// Stops the spinners and waits until each has, then frees the case.
    /// False, leaking the case, if one did not stop.
    auto finish(PlaceCase *const c) -> bool {
        stop_spinners(*c);
        for (auto const &spinner: c->spinner) {
            if (!until(spinner.done)) {
                return false;
            }
        }
        delete c;
        return true;
    }

    /// The spinners of |c| among the threads of |shot|, in the queue's order.
    struct Order {
        Thread *thread[NUM_SPINNERS]{};
        usize count = 0;
    };

    auto spinners_in(PlaceCase const &c, SchedulerTestAccess::Snapshot const &shot) -> Order {
        Order order;
        for (usize i = 0; i < shot.num_queued; ++i) {
            for (auto const &spinner: c.spinner) {
                if (shot.queued[i] == spinner.thread && order.count < NUM_SPINNERS) {
                    order.thread[order.count] = spinner.thread;
                    order.count += 1;
                }
            }
        }
        return order;
    }

    auto same(Order const &a, Order const &b) -> bool {
        if (a.count != b.count) {
            return false;
        }
        for (usize i = 0; i < a.count; ++i) {
            if (a.thread[i] != b.thread[i]) {
                return false;
            }
        }
        return true;
    }

    auto queued(SchedulerTestAccess::Snapshot const &shot, Thread const *const thread) -> bool {
        for (usize i = 0; i < shot.num_queued; ++i) {
            if (shot.queued[i] == thread) {
                return true;
            }
        }
        return false;
    }

    /// The test thread kept on one CPU for a scope.
    class Pinned {
      public:
        explicit Pinned(CpuNum const cpu) {
            Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(cpu));
            // The thread moves at its next reschedule, which the sleep is.
            auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }

        ~Pinned() {
            Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
        }

        Pinned(Pinned const &) = delete;
        auto operator=(Pinned const &) -> Pinned & = delete;
    };

    auto can_run() -> bool {
        return Cpu::num_online_cpus() >= 2 && Cpu::is_online(SPINNERS_CPU) &&
               Cpu::is_online(TEST_CPU);
    }

    /// The head of the queue has its profile changed, and is still the head.
    KTEST(RrPlace, ARePlacedThreadKeepsItsPlace) {
        if constexpr (SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("round-robin only: Fair places a thread by its own measure");
        }
        if (!can_run()) {
            KTEST_SKIP("needs the spinners' CPU and the test's online");
        }

        auto *const c = new (mm::ALLOC_KERNEL) PlaceCase{};
        ASSERT_NONNULL(c, "allocate the case");
        if (!start_spinners(*c)) {
            FAIL("every spinner starts and runs; leaking the case");
        }

        auto judged = false;
        auto kept = false;
        for (usize trial = 0; trial < TRIALS && !judged; ++trial) {
            auto const before = SchedulerTestAccess::snapshot(SPINNERS_CPU);
            auto const order_before = spinners_in(*c, before);
            if (order_before.count < 2) {
                // Nothing to keep the place of: a thread alone at the head is
                // at the back as well.
                continue;
            }

            auto priority = task::DEFAULT_PRIORITY;
            if (trial % 2 == 0) {
                priority = RAISED_PRIORITY;
            }
            order_before.thread[0]->override_base_profile(
                task::BaseProfile(static_cast<i32>(priority)));

            auto const after = SchedulerTestAccess::snapshot(SPINNERS_CPU);
            auto const order_after = spinners_in(*c, after);
            // A switch reorders the queue; a reschedule of that CPU that is
            // between taking the head out and putting it back hides it, and
            // has not counted its switch yet. Neither is this trial's to judge.
            if (after.switches != before.switches || order_after.count != order_before.count) {
                continue;
            }
            judged = true;
            kept = same(order_before, order_after);
            auto outcome = "moved";
            if (kept) {
                outcome = "kept its place";
            }
            log::info("rrplace: trial {}: {} spinners waiting, the head {}", trial,
                      order_before.count, outcome);
        }

        EXPECT_TRUE(judged, "a trial saw the queue hold still between its two readings");
        EXPECT_TRUE(kept, "the head of the queue is still at the head after its profile changed");

        if (!finish(c)) {
            FAIL("every spinner stops; leaking the case");
        }
    }

    /// The spinners' CPU picks the head while the test holds its PI lock, lets
    /// go of its run queue lock to wait, and puts the head back; once the lock
    /// is let go, the head is what runs.
    KTEST(RrPlace, APickThatWaitsKeepsThePickedThreadFirst) {
        if constexpr (SCHED_NORMAL_DISCIPLINE_FAIR) {
            KTEST_SKIP("round-robin only: Fair places a thread by its own measure");
        }
        if (!can_run()) {
            KTEST_SKIP("needs the spinners' CPU and the test's online");
        }

        Pinned const pinned{TEST_CPU};
        auto *const c = new (mm::ALLOC_KERNEL) PlaceCase{};
        ASSERT_NONNULL(c, "allocate the case");
        if (!start_spinners(*c)) {
            FAIL("every spinner starts and runs; leaking the case");
        }

        auto judged = false;
        auto ran_first = false;
        for (usize trial = 0; trial < TRIALS && !judged; ++trial) {
            auto const before = SchedulerTestAccess::snapshot(SPINNERS_CPU);
            auto const order = spinners_in(*c, before);
            if (order.count < 2) {
                continue;
            }
            auto *const head = order.thread[0];

            // Holds the head's PI lock and asks the spinners' CPU to
            // reschedule: its pick takes the head, cannot take its PI lock,
            // takes it out of the queue and lets go of the run queue lock to
            // wait. The hold ends once the head is seen out of the queue with
            // no switch made.
            auto in_window = false;
            {
                Guard<sync::ChainSpinLock, IrqSave> pi_guard{head->get_pi_lock()};
                SchedulerTestAccess::reschedule(SPINNERS_CPU);
                auto const give_up = time::SteadyClock::now() + PICK_WITHIN;
                while (time::SteadyClock::now() < give_up) {
                    auto const shot = SchedulerTestAccess::snapshot(SPINNERS_CPU);
                    if (shot.switches != before.switches) {
                        break;
                    }
                    if (!queued(shot, head)) {
                        in_window = true;
                        break;
                    }
                    arch::spin_hint();
                }
            }
            if (!in_window) {
                continue;
            }

            // The pick gets the lock, puts the head back and picks again.
            auto const give_up = time::SteadyClock::now() + STUCK_AFTER;
            auto shot = SchedulerTestAccess::snapshot(SPINNERS_CPU);
            while (shot.switches == before.switches && time::SteadyClock::now() < give_up) {
                auto _ = Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
                shot = SchedulerTestAccess::snapshot(SPINNERS_CPU);
            }
            if (shot.switches != before.switches + 1) {
                // A slice ended as well; which switch ran what is not known.
                continue;
            }
            judged = true;
            ran_first = shot.current == head;
            auto outcome = "another thread";
            if (ran_first) {
                outcome = "the head";
            }
            log::info("rrplace: trial {}: the pick that waited ran {}", trial, outcome);
        }

        EXPECT_TRUE(judged, "a trial caught the pick waiting for the head's PI lock");
        EXPECT_TRUE(ran_first, "the thread the pick waited for is the one that runs");

        if (!finish(c)) {
            FAIL("every spinner stops; leaking the case");
        }
    }
} // namespace
} // namespace ours
