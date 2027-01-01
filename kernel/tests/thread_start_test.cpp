/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// ThreadStart.*: a user thread's start, which makes the kernel thread first,
// with no lock held, and then joins it to its process in one step.
//
//   - a start the process refuses leaves the thread as it was and no kernel
//     thread behind;
//   - a thread starts once;
//   - starts on one CPU and a kill on another end in a dead process with no
//     kernel thread left, whichever came first;
//   - a process that fails to reach its creator is ended by its last holder
//     and by no other.
//
// The threads start at an address where nothing is mapped: each dies of its
// first instruction, and its process with it. In the kernel, because a program
// cannot place a kill inside another CPU's start, nor count kernel threads.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/job_dispatcher.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/thread_dispatcher.hpp>
#include <ours/object/vma_dispatcher.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer.hpp>

#include <array>
#include <atomic>

#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>

namespace ours {
namespace {
    using object::Handle;
    using object::JobDispatcher;
    using object::KernelHandle;
    using object::ProcessDispatcher;
    using object::ThreadDispatcher;
    using object::VmaDispatcher;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    constexpr auto NAME = "start/user";
    /// In the user half, and never mapped.
    constexpr auto NOWHERE = ThreadDispatcher::TaskState{.entry = VirtAddr{0x10'0000'0000}};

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

    auto no_kernel_thread_is_left() -> bool {
        return poll_until([] { return task::SchedulerTestAccess::num_spawned(NAME) == 0; });
    }

    struct Program {
        KernelHandle<ProcessDispatcher> process;
        KernelHandle<VmaDispatcher> root_vma;
        Rights rights = Rights::None;

        [[nodiscard]]
        auto make() -> Status {
            Rights root_rights = Rights::None;
            return ProcessDispatcher::create(JobDispatcher::root_job(), "start", process, rights,
                                             root_vma, root_rights);
        }

        [[nodiscard]]
        auto add_thread() -> KernelHandle<ThreadDispatcher> {
            KernelHandle<ThreadDispatcher> thread;
            auto _ = ThreadDispatcher::create(process.dispatcher(), NAME, &thread);
            return thread;
        }

        [[nodiscard]]
        auto is_terminated() -> bool {
            return !!(process.dispatcher()->signals() & Signals::Terminated);
        }
    };

    KTEST(ThreadStart, ARefusedStartLeavesTheThreadUnstartedAndNoKernelThread) {
        Program program;
        ASSERT_OK(program.make());
        auto thread = program.add_thread();
        ASSERT_TRUE(static_cast<bool>(thread.dispatcher()), "make a thread");

        EXPECT_EQ(thread.dispatcher()->start(NOWHERE, false), Status::BadState,
                  "a later thread needs a running process");
        EXPECT_TRUE(no_kernel_thread_is_left(), "the one made for it is gone");
        EXPECT_EQ(thread.dispatcher()->signals(), Signals::None, "the thread has not started");

        EXPECT_OK(thread.dispatcher()->start(NOWHERE, true), "and starts all the same");
        EXPECT_TRUE(poll_until([&] { return program.is_terminated(); }));
        EXPECT_EQ(thread.dispatcher()->start(NOWHERE, true), Status::BadState, "but only once");
        EXPECT_TRUE(no_kernel_thread_is_left());
    }

    KTEST(ThreadStart, ADeadProcessTakesNoThread) {
        Program program;
        ASSERT_OK(program.make());
        auto thread = program.add_thread();
        ASSERT_TRUE(static_cast<bool>(thread.dispatcher()), "make a thread");
        program.process.dispatcher()->kill(1);
        EXPECT_TRUE(program.is_terminated(), "a process with no thread is dead at once");
        EXPECT_EQ(thread.dispatcher()->start(NOWHERE, true), Status::BadState);
        EXPECT_TRUE(no_kernel_thread_is_left());
    }

    KTEST(ThreadStart, AProcessEndsWithItsLastHolderAndNoSooner) {
        Program program;
        ASSERT_OK(program.make());
        auto process = program.process.dispatcher();
        // A debugger that found the process through its job while its creator still had it.
        auto found = JobDispatcher::root_job()->lookup_process(process->koid());
        ASSERT_TRUE(static_cast<bool>(found), "a job lists a process from its creation");
        auto other = Handle::make_from_existing(ustl::move(found), program.rights);
        ASSERT_TRUE(static_cast<bool>(other), "a second holder");

        program.process.reset();
        EXPECT_FALSE(!!(process->signals() & Signals::Terminated),
                     "the creator's failure does not end it under the other");
        other.reset();
        EXPECT_TRUE(!!(process->signals() & Signals::Terminated), "the last holder's going does");
    }

    /// One process, started by one thread and killed by another.
    struct Race {
        static constexpr usize THREADS = 4;

        Program program;
        std::array<KernelHandle<ThreadDispatcher>, THREADS> threads;
        std::array<Status, THREADS> answers{};
        usize delay = 0;
        std::atomic<u32> arrived{0};

        auto meet() -> void {
            arrived.fetch_add(1, std::memory_order_acq_rel);
            while (arrived.load(std::memory_order_acquire) < 2) {
                Thread::Current::yield();
            }
        }
    };

    auto starter_routine(void *const arg) -> i32 {
        auto &race = *static_cast<Race *>(arg);
        race.meet();
        for (usize i = 0; i < Race::THREADS; ++i) {
            race.answers[i] = race.threads[i].dispatcher()->start(NOWHERE, i == 0);
        }
        return 0;
    }

    KTEST(ThreadStart, AKillAgainstStartsLeavesNothingRunning) {
        constexpr usize ROUNDS = 60;
        usize num_started = 0;
        usize num_refused = 0;
        for (usize round = 0; round < ROUNDS; ++round) {
            Race race;
            race.delay = round * 200;
            ASSERT_OK(race.program.make());
            for (auto &thread: race.threads) {
                thread = race.program.add_thread();
                ASSERT_TRUE(static_cast<bool>(thread.dispatcher()), "make a thread");
            }
            auto *const starter =
                Thread::spawn("start/starter", starter_routine, &race, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(starter, "start the starting thread");
            auto _ = starter->resume();
            race.meet();
            for (usize spin = 0; spin < race.delay; ++spin) {
                arch::spin_hint();
            }
            race.program.process.dispatcher()->kill(1);
            ASSERT_OK(starter->join(nullptr, time::Deadline::infinite()));

            EXPECT_TRUE(poll_until([&] { return race.program.is_terminated(); }),
                        "round {}: the process dies", round);
            EXPECT_TRUE(no_kernel_thread_is_left(), "round {}: and every kernel thread with it",
                        round);
            for (usize i = 0; i < Race::THREADS; ++i) {
                auto const ended =
                    !!(race.threads[i].dispatcher()->signals() & Signals::Terminated);
                if (race.answers[i] == Status::Ok) {
                    EXPECT_TRUE(ended, "round {}: a thread that started has ended", round);
                    num_started += 1;
                } else {
                    EXPECT_EQ(race.answers[i], Status::BadState);
                    EXPECT_FALSE(ended, "round {}: a thread refused never was", round);
                    num_refused += 1;
                }
            }
        }
        log::info("threadstart: {} starts taken, {} refused", num_started, num_refused);
    }
} // namespace
} // namespace ours
