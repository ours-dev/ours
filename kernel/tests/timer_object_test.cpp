/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// TimerObject.*: a timer object that expires raises Signals::Signaled from a Dpc, since the
// signal is raised under a Mutex and the expiry runs in interrupt context:
//
//   - the expiry interrupts the thread that holds the object's lock, or runs while a thread on
//     another CPU holds it, and the thread it interrupted goes on;
//   - a timer cancelled, armed again or closed before its Dpc has run.
//
// In the second group the thread keeps preemption off. The Dpc's worker is pinned to the CPU that
// took the interrupt, this one, so the Dpc stays queued until the test lets it run.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/object/event_ring_dispatcher.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/observer.hpp>
#include <ours/object/timer_dispatcher.hpp>
#include <ours/signals.hpp>
#include <ours/task/auto_preempt_disabler.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <ustl/option.hpp>

namespace ours {
namespace {
    using object::EventRingDispatcher;
    using object::Handle;
    using object::HandleTable;
    using object::KernelHandle;
    using object::SignalObserver;
    using object::TimerDispatcher;
    using task::Thread;

    /// How long an expiry or a Dpc may take before the test calls it lost.
    constexpr auto LOST_AFTER = Seconds(5);
    /// How long the holder on the other CPU keeps the lock if nobody tells it to let go.
    constexpr auto HOLD_AT_MOST = Milliseconds(500);
    /// How long the test waits to see that something did not happen.
    constexpr auto SETTLE = Milliseconds(20);
    constexpr auto EXPIRES_IN = Milliseconds(2);

    template <typename Condition>
    auto spin_until(Condition const &condition, Duration const limit = LOST_AFTER) -> bool {
        auto const give_up = time::SteadyClock::now() + limit;
        while (!condition()) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            arch::spin_hint();
        }
        return true;
    }

    template <typename Condition>
    auto poll_until(Condition const &condition) -> bool {
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!condition()) {
            if (time::SteadyClock::now() >= give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        }
        return true;
    }

    auto settle() -> void {
        auto _ = Thread::Current::sleep_for(SETTLE, task::Interruptible::No);
    }

    /// Keeps the calling thread on the CPU it is on, which is where a timer it arms expires.
    class StayOnThisCpu final {
      public:
        StayOnThisCpu() {
            task::AutoPreemptDisabler const no_preemption;
            m_cpu = Cpu::id();
            Thread::Current::get()->set_cpu_affinity_hard(CpuMask::of(m_cpu));
        }

        ~StayOnThisCpu() {
            Thread::Current::get()->set_cpu_affinity_hard(cpu_all_mask());
        }

        StayOnThisCpu(StayOnThisCpu const &) = delete;
        auto operator=(StayOnThisCpu const &) -> StayOnThisCpu & = delete;

        [[nodiscard]]
        auto cpu() const -> CpuNum {
            return m_cpu;
        }

      private:
        CpuNum m_cpu = INVALID_CPU_NUM;
    };

    class CountingObserver final: public SignalObserver {
      public:
        auto on_match(Signals const) -> void override {
            m_matches.fetch_add(1, std::memory_order_relaxed);
        }

        auto on_cancel(Signals const) -> void override {}

        [[nodiscard]]
        auto matches() const -> u32 {
            return m_matches.load(std::memory_order_relaxed);
        }

      private:
        std::atomic<u32> m_matches{0};
    };

    /// A timer object with one handle, and a ring that gets its completions.
    class TestTimer final {
      public:
        [[nodiscard]]
        auto open() -> Status {
            KernelHandle<TimerDispatcher> made;
            Rights rights = Rights::None;
            if (auto const status = TimerDispatcher::create(&made, &rights); status != Status::Ok) {
                return status;
            }
            auto ring = EventRingDispatcher::create(
                ustl::Arc<HandleTable>::adopt(new (mm::ALLOC_KERNEL) HandleTable()),
                EventRingCreateOptions::None);
            if (!ring) {
                return ring.unwrap_err();
            }
            m_ring = ustl::move(ring->ring);
            m_timer = made.dispatcher();
            m_handle = Handle::make(ustl::move(made), rights, Handle::Charge::Nobody);
            return m_handle ? Status::Ok : Status::NoResource;
        }

        [[nodiscard]]
        auto arm() -> Status {
            auto slot = EventRingDispatcher::reserve(m_ring.dispatcher(), 1,
                                                     EventRingDispatcher::For::Answer);
            return m_timer->arm_ring(time::Deadline::at(time::SteadyClock::now() + EXPIRES_IN),
                                     ustl::move(slot), 1);
        }

        /// Spins, so that it can be called with preemption off or a lock held.
        [[nodiscard]]
        auto expired_times(u32 const count, Duration const limit = LOST_AFTER) const -> bool {
            auto const &queue = m_ring.dispatcher()->view().cq_ctrl();
            return spin_until([&] { return queue.tail.load(std::memory_order_acquire) >= count; },
                              limit);
        }

        [[nodiscard]]
        auto signaled() const -> bool {
            return !!(m_timer->signals() & Signals::Signaled);
        }

        auto close_handle() -> void {
            m_handle.reset();
        }

        [[nodiscard]]
        auto handle() const -> Handle const & {
            return *m_handle;
        }

        [[nodiscard]]
        auto object() -> ustl::Arc<TimerDispatcher> & {
            return m_timer;
        }

      private:
        /// Where the expiries go. Nobody reads them, so there are no more than it holds.
        KernelHandle<EventRingDispatcher> m_ring;
        ustl::Arc<TimerDispatcher> m_timer;
        ustl::Box<Handle> m_handle;
    };

    /// A thread that takes a timer object's lock and keeps it until told to let go.
    struct Holder {
        TimerDispatcher &timer;
        std::atomic<bool> holds{false};
        std::atomic<bool> let_go{false};

        static auto run(void *const arg) -> i32 {
            auto &self = *static_cast<Holder *>(arg);
            lockdep::Guard const guard{self.timer.get_lock()};
            self.holds.store(true, std::memory_order_release);
            auto const told = spin_until(
                [&] { return self.let_go.load(std::memory_order_acquire); }, HOLD_AT_MOST);
            return told ? 0 : 1;
        }
    };

    auto another_active_cpu(CpuNum const than) -> ustl::Option<CpuNum> {
        ustl::Option<CpuNum> found;
        task::Scheduler::peek_active_mask().for_each([&](CpuNum const cpu) {
            if (cpu != than && found.is_none()) {
                found = ustl::some(cpu);
            }
        });
        return found;
    }

    KTEST(TimerObject, ExpiresOnTheThreadThatHoldsItsLock) {
        TestTimer timer;
        ASSERT_OK(timer.open());
        StayOnThisCpu const here;

        ASSERT_OK(timer.arm());
        {
            lockdep::Guard const guard{timer.object()->get_lock()};
            EXPECT_TRUE(timer.expired_times(1));
        }
        EXPECT_TRUE(poll_until([&] { return timer.signaled(); }));
    }

    KTEST(TimerObject, ExpiresWhileAnotherCpuHoldsItsLock) {
        TestTimer timer;
        ASSERT_OK(timer.open());
        StayOnThisCpu const here;
        auto const other = another_active_cpu(here.cpu());
        if (other.is_none()) {
            KTEST_SKIP("one active CPU, nobody else to hold the lock");
        }

        Holder holder{*timer.object()};
        auto *const thread =
            Thread::spawn("timer/holder", Holder::run, &holder, task::DEFAULT_PRIORITY);
        ASSERT_TRUE(thread != nullptr);
        thread->set_cpu_affinity_hard(CpuMask::of(*other));
        // Armed first: arming takes the lock.
        auto const armed = timer.arm();
        auto const resumed = thread->resume();

        auto const held = spin_until([&] { return holder.holds.load(std::memory_order_acquire); });
        auto const expired = timer.expired_times(1);
        holder.let_go.store(true, std::memory_order_release);

        i32 gave_up = 0;
        ASSERT_OK(thread->join(&gave_up, time::Deadline::infinite()));
        EXPECT_OK(armed);
        EXPECT_OK(resumed);
        EXPECT_TRUE(held);
        EXPECT_TRUE(expired);
        EXPECT_EQ(0, gave_up, "the interrupted thread waited for the lock's holder");
        EXPECT_TRUE(poll_until([&] { return timer.signaled(); }));
    }

    KTEST(TimerObject, ACancelBeforeTheSignalTellsObserversAndLeavesNone) {
        TestTimer timer;
        ASSERT_OK(timer.open());
        StayOnThisCpu const here;
        CountingObserver observer;
        ASSERT_OK(timer.object()->attach_observer(&observer, timer.handle(), Signals::Signaled));

        {
            task::AutoPreemptDisabler const no_preemption;
            EXPECT_OK(timer.arm());
            EXPECT_TRUE(timer.expired_times(1));
            timer.object()->cancel();
            EXPECT_FALSE(timer.signaled());
            EXPECT_EQ(1u, observer.matches());
        }
        settle();
        EXPECT_FALSE(timer.signaled());
        EXPECT_EQ(1u, observer.matches());

        Signals ignored = Signals::None;
        EXPECT_OK(timer.object()->detach_observer(&observer, &ignored));
    }

    KTEST(TimerObject, ExpiresAgainBeforeTheFirstSignal) {
        TestTimer timer;
        ASSERT_OK(timer.open());
        StayOnThisCpu const here;

        {
            task::AutoPreemptDisabler const no_preemption;
            EXPECT_OK(timer.arm());
            EXPECT_TRUE(timer.expired_times(1));
            EXPECT_OK(timer.arm());
            EXPECT_FALSE(timer.signaled());
            EXPECT_TRUE(timer.expired_times(2));
        }
        EXPECT_TRUE(poll_until([&] { return timer.signaled(); }));
    }

    KTEST(TimerObject, ClosedBeforeTheSignalRaisesNone) {
        TestTimer timer;
        ASSERT_OK(timer.open());
        StayOnThisCpu const here;

        {
            task::AutoPreemptDisabler const no_preemption;
            EXPECT_OK(timer.arm());
            EXPECT_TRUE(timer.expired_times(1));
            timer.close_handle();
        }
        settle();
        EXPECT_FALSE(timer.signaled());
    }

    KTEST(TimerObject, LivesUntilItsDpcHasRun) {
        TestTimer timer;
        ASSERT_OK(timer.open());
        StayOnThisCpu const here;
        auto const watch = timer.object().downgrade();

        {
            task::AutoPreemptDisabler const no_preemption;
            EXPECT_OK(timer.arm());
            EXPECT_TRUE(timer.expired_times(1));
            timer.close_handle();
            timer.object().reset();
            EXPECT_FALSE(watch.expired());
        }
        EXPECT_TRUE(poll_until([&] { return watch.expired(); }));
    }
} // namespace
} // namespace ours
