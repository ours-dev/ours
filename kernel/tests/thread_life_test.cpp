/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// ThreadLife.*: the two ends of a thread's life, which no other thread may
// see half done.
//
//   - the boot CPU's idle thread runs on its own guarded stack, as every other
//     CPU's does, and the boot thread is gone;
//   - a thread killed before it was started exits as any other does, telling
//     its callbacks, and its entry never runs;
//   - a thread suspended before it was started parks ahead of its entry;
//   - every spawned thread starts on a cache line;
//   - a thread that exits lets go of the wait queues it owns, and none is given
//     to it from then on.
//
// In the kernel, because every one of them is the scheduler's and the boot
// path's doing.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/thread_dispatcher.hpp>
#include <ours/sync/event.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/user_thread_callbacks.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer.hpp>

#include <atomic>

#include "owned_wait_queue_test_access.hpp"
#include "scheduler_test_access.hpp"
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <ktest/thread_group.hpp>

namespace ours {
namespace {
    using task::OwnedWaitQueue;
    using task::Thread;
    using OwqAccess = task::OwnedWaitQueueTestAccess;

    constexpr auto LOST_AFTER = Seconds(5);
    constexpr auto POLL_INTERVAL = Milliseconds(1);
    /// Long enough for a thread wrongly started to have run its entry.
    constexpr auto WOULD_HAVE_RUN = Milliseconds(20);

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

    auto note_that_it_ran(void *arg) -> i32 {
        static_cast<std::atomic<bool> *>(arg)->store(true, std::memory_order_release);
        return 7;
    }

    /// Where a timer's handler found its CPU.
    struct StackProbe {
        std::atomic<bool> ran{false};
        bool on_idle_thread = false;
        bool on_its_stack = false;
    };

    /// Sleeps on |cpu| until a timer has interrupted what runs there meanwhile.
    auto probe_idle_stack(StackProbe &probe) -> void {
        time::Timer timer;
        timer.activate(deadline_after(POLL_INTERVAL), [&probe](time::Timer *) {
            auto *const thread = Thread::Current::get();
            auto const sp = VirtAddr{reinterpret_cast<usize>(__builtin_frame_address(0))};
            auto const &stack = thread->kernel_stack();
            probe.on_idle_thread = thread->is_idle_thread();
            probe.on_its_stack = sp >= stack.base() && sp < stack.top();
            probe.ran.store(true, std::memory_order_release);
            return time::Timer::HandlerResult::Handled;
        });
        auto _ = Thread::Current::sleep_for(POLL_INTERVAL * 5, task::Interruptible::No);
        timer.cancel();
    }

    KTEST(ThreadLife, EveryIdleThreadRunsOnItsOwnStack) {
        auto const affinity = CpuMask(Cpu::online_mask());
        affinity.for_each([](CpuNum const cpu) {
            Thread::Current::migrate_to(cpu);
            // Another thread may run there when the timer fires.
            for (auto tries = 0; tries < 100; ++tries) {
                StackProbe probe;
                probe_idle_stack(probe);
                if (probe.ran.load(std::memory_order_acquire) && probe.on_idle_thread) {
                    EXPECT_TRUE(probe.on_its_stack, "CPU {}'s idle thread is off its stack", cpu);
                    return;
                }
            }
            EXPECT_TRUE(false, "CPU {} was never found idle", cpu);
        });
        Thread::Current::get()->set_cpu_affinity_hard(affinity);
    }

    KTEST(ThreadLife, TheBootThreadIsGone) {
        EXPECT_EQ(task::SchedulerTestAccess::num_spawned("boot"), 0_usize);
        EXPECT_EQ(task::SchedulerTestAccess::num_spawned("Idle/0"), 1_usize);
    }

    KTEST(ThreadLife, EverySpawnedThreadStartsOnACacheLine) {
        constexpr auto CACHE_LINE_SIZE = 64_usize;
        ktest::ThreadGroup threads;
        // Several, since the first object of a slab is aligned to its page whatever is asked.
        for (auto nth = 0; nth < 8; ++nth) {
            auto *const thread =
                threads.spawn("life/aligned", note_that_it_ran, nullptr, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(thread);
            EXPECT_EQ(reinterpret_cast<usize>(thread) % CACHE_LINE_SIZE, 0_usize);
        }
    }

    KTEST(ThreadLife, AThreadKilledBeforeItStartsNeverRuns) {
        std::atomic<bool> ran{false};
        auto *const thread =
            Thread::spawn("life/killed", note_that_it_ran, &ran, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread);

        EXPECT_OK(thread->kill());
        EXPECT_OK(thread->resume(), "a resume does not take the kill back");
        auto retcode = i32{-1};
        EXPECT_OK(thread->join(&retcode, deadline_after(LOST_AFTER)));
        EXPECT_FALSE(ran.load(std::memory_order_acquire), "its entry never ran");
        EXPECT_EQ(retcode, 0);
    }

    KTEST(ThreadLife, ADetachedThreadKilledBeforeItStartsIsFreed) {
        constexpr auto NAME = "life/unstarted";
        std::atomic<bool> ran{false};
        auto *const thread = Thread::spawn(NAME, note_that_it_ran, &ran, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread);
        ASSERT_EQ(task::SchedulerTestAccess::num_spawned(NAME), 1_usize);

        EXPECT_OK(thread->detach());
        EXPECT_OK(thread->kill());
        EXPECT_TRUE(poll_until([&] { return task::SchedulerTestAccess::num_spawned(NAME) == 0; }),
                    "it leaves the list");
        auto _ = Thread::Current::sleep_for(WOULD_HAVE_RUN, task::Interruptible::No);
        EXPECT_FALSE(ran.load(std::memory_order_acquire), "its entry never ran");
    }

    /// What a user thread's layer is told of its end, in order.
    struct EndNotes final: public task::UserThreadCallbacks {
        auto on_suspend() -> void override {}
        auto on_resume() -> void override {}
        auto on_user_exception(task::ExceptionContext const &) -> task::ExceptionOutcome override {
            return task::ExceptionOutcome::End;
        }
        auto on_exit() -> void override {
            has_exited.store(true, std::memory_order_release);
        }
        auto on_destroy() -> void override {
            had_exited = has_exited.load(std::memory_order_acquire);
            // The last touch: the test frees this once it reads it.
            is_destroyed.store(true, std::memory_order_release);
        }

        std::atomic<bool> ran{false};
        std::atomic<bool> has_exited{false};
        bool had_exited = false;
        std::atomic<bool> is_destroyed{false};
    };

    KTEST(ThreadLife, AUserThreadKilledBeforeItStartsTellsItsCallbacks) {
        auto *const notes = new (mm::ALLOC_KERNEL) EndNotes;
        ASSERT_NONNULL(notes);
        auto *const thread =
            Thread::spawn("life/user", note_that_it_ran, &notes->ran, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            delete notes;
            FAIL("the thread is made");
        }
        thread->attach_user_thread(*notes, *mm::VmAspace::kernel_aspace());

        EXPECT_OK(thread->kill());
        ASSERT_TRUE(poll_until([&] { return notes->is_destroyed.load(std::memory_order_acquire); }),
                    "it is freed; leaking its callbacks");
        EXPECT_TRUE(notes->had_exited, "told of the exit before it was freed");
        EXPECT_FALSE(notes->ran.load(std::memory_order_acquire), "its entry never ran");
        delete notes;
    }

    KTEST(ThreadLife, ThreadDispatcherCurrentIsNullWithCustomUserCallbacks) {
        struct CustomProbe final: public task::UserThreadCallbacks {
            auto on_suspend() -> void override {}
            auto on_resume() -> void override {}
            auto on_user_exception(task::ExceptionContext const &)
                -> task::ExceptionOutcome override {
                return task::ExceptionOutcome::End;
            }
            auto on_exit() -> void override {
                exit_current = object::ThreadDispatcher::current();
            }
            auto on_destroy() -> void override {
                is_destroyed.store(true, std::memory_order_release);
            }

            object::ThreadDispatcher *entry_current =
                reinterpret_cast<object::ThreadDispatcher *>(1);
            object::ThreadDispatcher *exit_current =
                reinterpret_cast<object::ThreadDispatcher *>(1);
            std::atomic<bool> is_destroyed{false};
        };

        auto *const probe = new (mm::ALLOC_KERNEL) CustomProbe;
        ASSERT_NONNULL(probe);
        auto *const thread = Thread::spawn(
            "life/custom-cb",
            [](void *const arg) -> i32 {
                auto &self = *static_cast<CustomProbe *>(arg);
                self.entry_current = object::ThreadDispatcher::current();
                return 0;
            },
            probe, task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            delete probe;
            FAIL("the thread is made");
        }
        thread->attach_user_thread(*probe, *mm::VmAspace::kernel_aspace());
        EXPECT_OK(thread->resume());

        ASSERT_TRUE(poll_until([&] { return probe->is_destroyed.load(std::memory_order_acquire); }),
                    "it is freed; leaking its callbacks");
        EXPECT_NULL(probe->entry_current,
                    "a thread with custom UserThreadCallbacks has no ThreadDispatcher");
        EXPECT_NULL(probe->exit_current, "and none during on_exit() either");
        delete probe;
    }

    KTEST(ThreadLife, AThreadSuspendedBeforeItStartsParksAheadOfItsEntry) {
        std::atomic<bool> ran{false};
        auto *const thread =
            Thread::spawn("life/suspended", note_that_it_ran, &ran, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread);

        EXPECT_OK(thread->suspend());
        auto _ = Thread::Current::sleep_for(WOULD_HAVE_RUN, task::Interruptible::No);
        EXPECT_TRUE(thread->is_state_initial(), "a suspend does not start it");

        EXPECT_OK(thread->resume(), "start it");
        EXPECT_TRUE(poll_until([&] { return thread->is_state_suspended(); }), "it parks");
        EXPECT_FALSE(ran.load(std::memory_order_acquire), "ahead of its entry");

        EXPECT_OK(thread->resume());
        auto retcode = i32{-1};
        EXPECT_OK(thread->join(&retcode, deadline_after(LOST_AFTER)));
        EXPECT_TRUE(ran.load(std::memory_order_acquire));
        EXPECT_EQ(retcode, 7);
    }

    KTEST(ThreadLife, AThreadKilledWhileParkedAheadOfItsEntryNeverRuns) {
        std::atomic<bool> ran{false};
        auto *const thread =
            Thread::spawn("life/suspended", note_that_it_ran, &ran, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread);

        EXPECT_OK(thread->suspend());
        EXPECT_OK(thread->resume());
        EXPECT_TRUE(poll_until([&] { return thread->is_state_suspended(); }), "it parks");
        EXPECT_OK(thread->kill());
        EXPECT_OK(thread->join(nullptr, deadline_after(LOST_AFTER)));
        EXPECT_FALSE(ran.load(std::memory_order_acquire), "its entry never ran");
    }

    /// A thread that is given a queue, or several tries at one, as it exits.
    struct Heir {
        sync::Event leave;
        std::atomic<bool> leaving{false};
    };

    auto wait_and_leave(void *arg) -> i32 {
        auto &heir = *static_cast<Heir *>(arg);
        auto _ = heir.leave.wait();
        heir.leaving.store(true, std::memory_order_release);
        return 0;
    }

    KTEST(ThreadLife, AnExitLetsGoOfTheQueuesTheThreadOwns) {
        Heir heir;
        OwnedWaitQueue queues[3];
        auto *const thread =
            Thread::spawn("life/owner", wait_and_leave, &heir, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(thread);
        auto _ = thread->resume();
        for (auto &queue: queues) {
            EXPECT_OK(queue.assign_owner(thread));
            EXPECT_EQ(OwqAccess::owner(queue), thread);
        }

        heir.leave.signal();
        EXPECT_TRUE(poll_until([&] { return thread->is_state_dead(); }), "it exits");
        for (auto &queue: queues) {
            EXPECT_NULL(OwqAccess::owner(queue), "its exit gave the queue up");
            EXPECT_EQ(queue.assign_owner(thread), Status::BadState, "a Dead thread owns nothing");
            EXPECT_NULL(OwqAccess::owner(queue));
            // Whatever is wrong above, no queue is left naming a thread about to be freed.
            EXPECT_OK(queue.assign_owner(nullptr));
        }
        EXPECT_OK(thread->join(nullptr, deadline_after(LOST_AFTER)));
    }

    /// Each round gives a queue to a thread over and over while it exits: each assignment lands
    /// before the exit, which takes it back, or is refused.
    KTEST(ThreadLife, NoQueueIsGivenToAThreadAsItExits) {
        constexpr auto ROUNDS = 200;
        auto given = usize{0};
        auto refused = usize{0};
        for (auto round = 0; round < ROUNDS; ++round) {
            Heir heir;
            OwnedWaitQueue queue;
            auto *const thread =
                Thread::spawn("life/heir", wait_and_leave, &heir, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(thread);
            auto _ = thread->resume();
            heir.leave.signal();

            auto const give_up = time::SteadyClock::now() + LOST_AFTER;
            auto status = Status::Ok;
            while (status == Status::Ok && time::SteadyClock::now() < give_up) {
                // Refused only once it is on its way out.
                status = queue.assign_owner(thread);
                if (status == Status::Ok) {
                    ++given;
                    EXPECT_OK(queue.assign_owner(nullptr));
                    // On one CPU the thread has to be let run.
                    Thread::Current::yield();
                }
            }
            EXPECT_EQ(status, Status::BadState, "round {}: it can own nothing once it exits",
                      round);
            refused += static_cast<usize>(status != Status::Ok);
            EXPECT_OK(thread->join(nullptr, deadline_after(LOST_AFTER)));
            EXPECT_NULL(OwqAccess::owner(queue), "round {}", round);
            if (status == Status::Ok) {
                break;
            }
        }
        EXPECT_EQ(refused, usize{ROUNDS});
        EXPECT_GT(given, 0_usize, "no round gave the thread the queue before it exited");
    }
} // namespace
} // namespace ours
