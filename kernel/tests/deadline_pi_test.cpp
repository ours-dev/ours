/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// DeadlinePi.*: verifies end-to-end dynamic CBS/EDF priority-inheritance propagation across the
// four Scheduler PI entry points (thread_base_profile_changed, upstream_thread_base_profile_changed,
// join_node_to_pi_graph, split_node_from_pi_graph), multi-hop OwnedWaitQueue chains, unowned queue
// sinks, and discipline-ranked WaitQueue ordering.
#include <ours/cpu.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/sync/event.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/rwlock.hpp>
#include <ours/task/deadline.hpp>
#include <ours/task/owned_wait_queue.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/scheduler_profiles.hpp>
#include <ours/task/thread.hpp>
#include <ours/task/wait_queue.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include "owned_wait_queue_test_access.hpp"
#include "scheduler_test_access.hpp"
#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <ktest/thread_group.hpp>
#include <ustl/box.hpp>

namespace ours {
namespace {
    using task::BaseProfile;
    using task::DeadlineParams;
    using task::Discipline;
    using task::OwnedWaitQueue;
    using task::OwnedWaitQueueTestAccess;
    using task::SchedDuration;
    using task::Scheduler;
    using task::SchedulerTestAccess;
    using task::Thread;
    using task::to_sched_duration;

    constexpr auto TIMEOUT = Seconds(10);
    constexpr auto POLL = Milliseconds(1);

    auto pick_test_cpu(CpuNum const avoid) -> CpuNum {
        auto chosen = INVALID_CPU_NUM;
        Scheduler::peek_active_mask().for_each([avoid, &chosen](CpuNum const cpu) {
            if (cpu != avoid && chosen == INVALID_CPU_NUM) {
                chosen = cpu;
            }
        });
        return chosen != INVALID_CPU_NUM ? chosen : avoid;
    }

    template <typename Cond>
    auto wait_until(Cond const &cond, Duration const limit = TIMEOUT) -> bool {
        auto const deadline = time::SteadyClock::now() + limit;
        while (!cond()) {
            if (time::SteadyClock::now() >= deadline) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(POLL, task::Interruptible::No);
        }
        return true;
    }

    struct SpinFlag {
        std::atomic<bool> started{false};
        std::atomic<bool> stop{false};
    };

    auto spin_worker(void *const arg) -> i32 {
        auto &flag = *static_cast<SpinFlag *>(arg);
        flag.started.store(true, std::memory_order_release);
        while (!flag.stop.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        return 0;
    }

    struct InversionCase {
        sync::Mutex mutex;
        std::atomic<bool> owner_locked{false};
        std::atomic<bool> release_allowed{false};
        std::atomic<bool> owner_released{false};
        std::atomic<bool> waiter_acquired{false};
        Discipline owner_boosted_discipline{Discipline::Normal};
    };

    auto low_owner_routine(void *const arg) -> i32 {
        auto &state = *static_cast<InversionCase *>(arg);
        state.mutex.acquire();
        state.owner_locked.store(true, std::memory_order_release);

        while (!state.release_allowed.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }
        state.owner_boosted_discipline =
            OwnedWaitQueueTestAccess::profile_of(*Thread::Current::get()).effective.discipline;
        state.mutex.release();
        state.owner_released.store(true, std::memory_order_release);
        return 0;
    }

    auto urgent_waiter_routine(void *const arg) -> i32 {
        auto &state = *static_cast<InversionCase *>(arg);
        state.mutex.acquire();
        state.waiter_acquired.store(true, std::memory_order_release);
        state.mutex.release();
        return 0;
    }

    struct BudgetConservationCase {
        sync::Mutex mutex;
        std::atomic<bool> owner_locked{false};
        std::atomic<bool> waiter_ready{false};
        std::atomic<bool> burn_now{false};
        SchedDuration waiter_initial_capacity{};
        SchedDuration waiter_slice_after_acquire{};
        task::SchedTime waiter_finish_after_acquire{};
    };

    auto burn_owner_routine(void *const arg) -> i32 {
        auto &state = *static_cast<BudgetConservationCase *>(arg);
        state.mutex.acquire();
        state.owner_locked.store(true, std::memory_order_release);

        while (!state.burn_now.load(std::memory_order_acquire)) {
            arch::spin_hint();
        }

        // Burn 5 ms of CPU time under the inherited Deadline reservation before releasing.
        auto const until = time::SteadyClock::now() + Milliseconds(5);
        while (time::SteadyClock::now() < until) {
            arch::spin_hint();
        }
        state.mutex.release();
        return 0;
    }

    auto budget_waiter_routine(void *const arg) -> i32 {
        auto &state = *static_cast<BudgetConservationCase *>(arg);
        state.waiter_ready.store(true, std::memory_order_release);
        state.mutex.acquire();
        SchedulerTestAccess::charge_cpu(Cpu::id());
        auto const dl = SchedulerTestAccess::deadline_state(*Thread::Current::get());
        state.waiter_slice_after_acquire = dl.time_slice_ns;
        state.waiter_finish_after_acquire = dl.finish_time;
        state.mutex.release();
        return 0;
    }

    struct TimedQueueWaiter {
        OwnedWaitQueue *queue = nullptr;
        Thread *owner = nullptr;
        Duration timeout{};
        std::atomic<bool> timed_out{false};
    };

    auto timed_owq_routine(void *const arg) -> i32 {
        auto &w = *static_cast<TimedQueueWaiter *>(arg);
        auto const dl = time::Deadline::at(time::SteadyClock::now() + w.timeout);
        auto const status = w.queue->park_and_assign_owner(Thread::Current::get(), w.owner, dl,
                                                           task::Interruptible::No);
        if (status == Status::TimeOut) {
            w.timed_out.store(true, std::memory_order_release);
        }
        return 0;
    }

    struct ThreeHopCase {
        sync::Mutex m0;
        sync::Mutex m1;
        sync::Event m1_release;
        std::atomic<bool> t2_holds_m1{false};
        std::atomic<bool> t1_holds_m0{false};
    };

    auto hop_t2_routine(void *const arg) -> i32 {
        auto &c = *static_cast<ThreeHopCase *>(arg);
        c.m1.acquire();
        c.t2_holds_m1.store(true, std::memory_order_release);
        auto _ = c.m1_release.wait();
        c.m1.release();
        return 0;
    }

    auto hop_t1_routine(void *const arg) -> i32 {
        auto &c = *static_cast<ThreeHopCase *>(arg);
        c.m0.acquire();
        c.t1_holds_m0.store(true, std::memory_order_release);
        c.m1.acquire();
        c.m1.release();
        c.m0.release();
        return 0;
    }

    auto hop_w0_routine(void *const arg) -> i32 {
        auto &c = *static_cast<ThreeHopCase *>(arg);
        c.m0.acquire();
        c.m0.release();
        return 0;
    }

    struct UnownedQueueCase {
        OwnedWaitQueue queue;
        std::atomic<bool> waiter_done{false};
    };

    auto unowned_waiter_routine(void *const arg) -> i32 {
        auto &c = *static_cast<UnownedQueueCase *>(arg);
        auto _ = c.queue.park_and_assign_owner(Thread::Current::get(), nullptr,
                                               time::Deadline::infinite(), task::Interruptible::No);
        c.waiter_done.store(true, std::memory_order_release);
        return 0;
    }

    struct WaitOrderEntry {
        task::WaitQueue *queue = nullptr;
        std::atomic<u32> *counter = nullptr;
        std::atomic<u32> woke_order{0};
    };

    auto wait_order_routine(void *const arg) -> i32 {
        auto &entry = *static_cast<WaitOrderEntry *>(arg);
        auto _ = entry.queue->park_thread(Thread::Current::get(), time::Deadline::infinite(),
                                          task::ThreadSignals::None, task::Interruptible::No);
        entry.woke_order.store(entry.counter->fetch_add(1, std::memory_order_acq_rel) + 1,
                               std::memory_order_release);
        return 0;
    }

    /// Wakes the queue's first waiter.
    ///
    /// Returns:
    /// - false: none waits
    auto wake_first(task::WaitQueue &queue) -> bool {
        ustl::Option<Thread::UnparkList> batch;
        {
            Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{queue.get_lock()};
            batch = queue.lock_for_notify_one<Thread::UnparkList>(Status::Ok);
        }
        if (!batch) {
            return false;
        }
        Scheduler::unpark_thread(ustl::move(*batch));
        return true;
    }

    struct RwLockPiCase {
        sync::RwLock rwlock;
        sync::Event release_writer;
        std::atomic<bool> writer_holding{false};
    };

    auto rw_writer_owner_routine(void *const arg) -> i32 {
        auto &c = *static_cast<RwLockPiCase *>(arg);
        c.rwlock.acquire();
        c.writer_holding.store(true, std::memory_order_release);
        auto _ = c.release_writer.wait();
        c.rwlock.release();
        return 0;
    }

    auto rw_reader_contender_routine(void *const arg) -> i32 {
        auto &c = *static_cast<RwLockPiCase *>(arg);
        c.rwlock.acquire_shared();
        c.rwlock.release_shared();
        return 0;
    }

    auto rw_writer_contender_routine(void *const arg) -> i32 {
        auto &c = *static_cast<RwLockPiCase *>(arg);
        c.rwlock.acquire();
        c.rwlock.release();
        return 0;
    }

    KTEST(DeadlinePi, ThreadBaseProfileChangedSwitchesBetweenNormalAndDeadlineLive) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs to override a live remote thread");
        }
        auto const here = Cpu::id();
        auto const remote = pick_test_cpu(here);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        SpinFlag hog_flag{};
        SpinFlag target_flag{};
        ktest::ThreadGroup threads{[&] {
            target_flag.stop.store(true, std::memory_order_release);
            hog_flag.stop.store(true, std::memory_order_release);
        }};

        auto *const hog = threads.spawn("dlpi/hog", spin_worker, &hog_flag,
                                        BaseProfile{static_cast<i32>(task::HIGHEST_PRIORITY)});
        ASSERT_NONNULL(hog, "spawned HIGHEST_PRIORITY hog");
        hog->set_cpu_affinity_hard(CpuMask::of(remote));
        auto _ = hog->resume();
        ASSERT_TRUE(wait_until([&] { return hog_flag.started.load(std::memory_order_acquire); }),
                    "hog spinning on remote CPU");

        auto *const target = threads.spawn("dlpi/override-target", spin_worker, &target_flag,
                                           BaseProfile{static_cast<i32>(task::LOWEST_PRIORITY)});
        ASSERT_NONNULL(target, "spawned LOWEST_PRIORITY target");
        target->set_cpu_affinity_hard(CpuMask::of(remote));
        _ = target->resume();

        // Override |target| from LOWEST_PRIORITY Normal to Deadline: must immediately preempt |hog|.
        DeadlineParams const dl1{to_sched_duration(Milliseconds(6)),
                                 to_sched_duration(Milliseconds(20))};
        target->override_base_profile(BaseProfile{dl1});
        EXPECT_TRUE(wait_until([&] { return target_flag.started.load(std::memory_order_acquire); },
                               Milliseconds(50)),
                    "promoting base profile to Deadline preempted HIGHEST_PRIORITY Normal hog");
        EXPECT_TRUE(SchedulerTestAccess::accounting_matches(remote),
                    "accounting matches after Normal -> Deadline override");

        // Override |target| live from 6ms/20ms to tighter 2ms/8ms DeadlineParams.
        DeadlineParams const dl2{to_sched_duration(Milliseconds(2)),
                                 to_sched_duration(Milliseconds(8))};
        target->override_base_profile(BaseProfile{dl2});
        auto const delta = SchedulerTestAccess::deadline_next_event_delta(remote);
        EXPECT_TRUE(delta.is_some() && *delta <= to_sched_duration(Milliseconds(2)),
                    "Deadline -> Deadline override re-armed preemption horizon to <= 2 ms");

        // Demote |target| back to DEFAULT_PRIORITY Normal.
        target->override_base_profile(BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY)});
        EXPECT_TRUE(SchedulerTestAccess::accounting_matches(remote),
                    "accounting matches after Deadline -> Normal demotion");

        threads.finish();
    }

    KTEST(DeadlinePi, NormalMutexOwnerInheritsDeadlinePreemptsHeavyNormalAndRestoresFair) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs to drive contended priority-inversion scenario");
        }
        auto const here = Cpu::id();
        auto const remote = pick_test_cpu(here);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        auto state = ustl::Box<InversionCase>::adopt(new (mm::ALLOC_KERNEL) InversionCase{});
        ASSERT_TRUE(state != nullptr, "allocated inversion case");
        SpinFlag hog_flag{};
        ktest::ThreadGroup threads{[&] {
            state->release_allowed.store(true, std::memory_order_release);
            hog_flag.stop.store(true, std::memory_order_release);
        }};

        auto *const owner = threads.spawn("dlpi/low-owner", low_owner_routine, state.as_ptr_mut(),
                                          BaseProfile{static_cast<i32>(task::LOWEST_PRIORITY)});
        ASSERT_NONNULL(owner, "spawned low owner");
        owner->set_cpu_affinity_hard(CpuMask::of(remote));
        auto _ = owner->resume();
        ASSERT_TRUE(wait_until([&] { return state->owner_locked.load(std::memory_order_acquire); }),
                    "low owner acquired mutex");

        // Start a HIGHEST_PRIORITY Normal hog on |remote| to starve |owner| unless PI promotes it.
        auto *const hog = threads.spawn("dlpi/med-hog", spin_worker, &hog_flag,
                                        BaseProfile{static_cast<i32>(task::HIGHEST_PRIORITY)});
        ASSERT_NONNULL(hog, "spawned hog");
        hog->set_cpu_affinity_hard(CpuMask::of(remote));
        _ = hog->resume();
        ASSERT_TRUE(wait_until([&] { return hog_flag.started.load(std::memory_order_acquire); }),
                    "hog running on remote");

        // Contend on |mutex| from a Deadline waiter pinned to |remote|.
        DeadlineParams const urgent_dl{to_sched_duration(Milliseconds(3)),
                                       to_sched_duration(Milliseconds(10))};
        auto *const waiter = threads.spawn("dlpi/urgent-waiter", urgent_waiter_routine,
                                           state.as_ptr_mut(), BaseProfile{urgent_dl});
        ASSERT_NONNULL(waiter, "spawned urgent waiter");
        waiter->set_cpu_affinity_hard(CpuMask::of(remote));
        _ = waiter->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*waiter); }),
                    "urgent waiter parked on mutex");

        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.discipline,
                  Discipline::Deadline, "low Normal owner inherited Discipline::Deadline");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.deadline.deadline,
                  urgent_dl.deadline, "low Normal owner inherited waiter's 10 ms deadline");

        // Allow |owner| to finish critical section while |hog| still wants the CPU.
        state->release_allowed.store(true, std::memory_order_release);
        EXPECT_TRUE(
            wait_until([&] { return state->waiter_acquired.load(std::memory_order_acquire); },
                       Milliseconds(100)),
            "boosted owner preempted HIGHEST_PRIORITY hog, released mutex, and waiter acquired");
        EXPECT_EQ(state->owner_boosted_discipline, Discipline::Deadline,
                  "owner executed critical section as Discipline::Deadline");
        EXPECT_TRUE(
            wait_until([&] { return state->owner_released.load(std::memory_order_acquire); }),
            "owner completed release");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.discipline,
                  Discipline::Normal, "owner restored Discipline::Normal after releasing mutex");

        threads.finish();
        EXPECT_TRUE(SchedulerTestAccess::accounting_matches(remote),
                    "remote CPU accounting clean after cross-discipline PI");
    }

    KTEST(DeadlinePi, SplitDeductsOwnerConsumedBudgetFromWaiterSlice) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs for deterministic owner burn measurement");
        }
        auto const here = Cpu::id();
        auto const remote = pick_test_cpu(here);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        auto state = ustl::Box<BudgetConservationCase>::adopt(new (mm::ALLOC_KERNEL)
                                                                  BudgetConservationCase{});
        ASSERT_TRUE(state != nullptr, "allocated budget case");
        state->waiter_initial_capacity = to_sched_duration(Milliseconds(14));
        ktest::ThreadGroup threads{[&] { state->burn_now.store(true, std::memory_order_release); }};

        auto *const owner = threads.spawn("dlpi/burn-owner", burn_owner_routine, state.as_ptr_mut(),
                                          BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY)});
        ASSERT_NONNULL(owner, "spawned owner");
        owner->set_cpu_affinity_hard(CpuMask::of(remote));
        auto _ = owner->resume();
        ASSERT_TRUE(wait_until([&] { return state->owner_locked.load(std::memory_order_acquire); }),
                    "owner holding mutex");

        DeadlineParams const w_params{state->waiter_initial_capacity,
                                      to_sched_duration(Milliseconds(100))};
        auto *const waiter = threads.spawn("dlpi/budget-waiter", budget_waiter_routine,
                                           state.as_ptr_mut(), BaseProfile{w_params});
        ASSERT_NONNULL(waiter, "spawned deadline waiter");
        waiter->set_cpu_affinity_hard(CpuMask::of(remote));
        _ = waiter->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*waiter); }),
                    "deadline waiter blocked on mutex");

        threads.finish();

        // Owner burned ~5 ms of waiter's 14 ms capacity before split; waiter must receive strictly
        // less than 11 ms rather than an uncharged 14 ms replenishment.
        EXPECT_GT(state->waiter_slice_after_acquire.raw(), 0,
                  "waiter retained positive remaining budget");
        EXPECT_LT(state->waiter_slice_after_acquire.raw(),
                  to_sched_duration(Milliseconds(11)).raw(),
                  "owner's 5 ms CPU execution was deducted from waiter's slice upon split");
    }

    KTEST(DeadlinePi, MultiWaiterMinDeadlineTightensOnJoinAndLoosensOnTimeout) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs to run beside an owner spinning as Deadline");
        }
        auto queue = ustl::Box<OwnedWaitQueue>::adopt(new (mm::ALLOC_KERNEL) OwnedWaitQueue{});
        ASSERT_TRUE(queue != nullptr, "allocated owned wait queue");

        SpinFlag owner_spin{};
        TimedQueueWaiter w_loose{.queue = queue.as_ptr_mut(), .timeout = Seconds(5)};
        TimedQueueWaiter w_tight{.queue = queue.as_ptr_mut(), .timeout = Milliseconds(15)};
        ktest::ThreadGroup threads{[&] { owner_spin.stop.store(true, std::memory_order_release); }};
        // Apart from the owner, which has to outlive every wait on its queue.
        ktest::ThreadGroup waiters{[&] {
            auto _ = queue->wake_threads(2, OwnedWaitQueue::default_wake_hook(),
                                         OwnedWaitQueue::WakeOption::None);
        }};

        auto *const owner = threads.spawn("dlpi/min-owner", spin_worker, &owner_spin,
                                          BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY)});
        ASSERT_NONNULL(owner, "spawned owner");
        auto _ = owner->resume();
        ASSERT_TRUE(wait_until([&] { return owner_spin.started.load(std::memory_order_acquire); }),
                    "owner running");

        DeadlineParams const loose_dl{to_sched_duration(Milliseconds(4)),
                                      to_sched_duration(Milliseconds(80))};
        DeadlineParams const tight_dl{to_sched_duration(Milliseconds(2)),
                                      to_sched_duration(Milliseconds(12))};

        w_loose.owner = owner;
        w_tight.owner = owner;
        auto *const t_loose =
            waiters.spawn("dlpi/w-loose", timed_owq_routine, &w_loose, BaseProfile{loose_dl});
        auto *const t_tight =
            waiters.spawn("dlpi/w-tight", timed_owq_routine, &w_tight, BaseProfile{tight_dl});
        ASSERT_TRUE(t_loose != nullptr && t_tight != nullptr, "spawned waiters");

        _ = t_loose->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*t_loose); }),
                    "loose waiter parked");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.deadline.deadline,
                  loose_dl.deadline, "owner inherited 80 ms deadline");

        _ = t_tight->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*t_tight); }),
                    "tight waiter parked");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.deadline.deadline,
                  tight_dl.deadline, "owner tightened to 12 ms min_deadline");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).inherited.uncapped_utilization,
                  loose_dl.utilization + tight_dl.utilization,
                  "owner summed both deadline utilizations");

        // Let |t_tight| time out while |t_loose| remains parked.
        ASSERT_TRUE(wait_until([&] { return w_tight.timed_out.load(std::memory_order_acquire); }),
                    "tight waiter timed out");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.discipline,
                  Discipline::Deadline, "owner remains Deadline from remaining loose waiter");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.deadline.deadline,
                  loose_dl.deadline,
                  "min_deadline recomputed back to 80 ms after 12 ms waiter timed out");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).inherited.uncapped_utilization,
                  loose_dl.utilization, "remaining utilization matches loose waiter");

        // Wake remaining waiter and tear down.
        auto const woke = queue->wake_threads(1, OwnedWaitQueue::default_wake_hook(),
                                              OwnedWaitQueue::WakeOption::None);
        EXPECT_EQ(woke, 1u, "woke loose waiter");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.discipline,
                  Discipline::Normal, "owner demoted back to Normal");

        waiters.finish();
        threads.finish();
    }

    KTEST(DeadlinePi, UpstreamBaseProfileOverridePropagatesAcrossThreeHopChain) {
        auto c = ustl::Box<ThreeHopCase>::adopt(new (mm::ALLOC_KERNEL) ThreeHopCase{});
        ASSERT_TRUE(c != nullptr, "allocated 3-hop case");
        ktest::ThreadGroup threads{[&] { c->m1_release.signal(); }};

        auto const p_t2 = static_cast<i32>(task::DEFAULT_PRIORITY);
        auto const p_t1 = static_cast<i32>(task::DEFAULT_PRIORITY + 2);
        auto const p_w0 = static_cast<i32>(task::DEFAULT_PRIORITY + 4);

        auto *const t2 =
            threads.spawn("dlpi/hop-t2", hop_t2_routine, c.as_ptr_mut(), BaseProfile{p_t2});
        auto *const t1 =
            threads.spawn("dlpi/hop-t1", hop_t1_routine, c.as_ptr_mut(), BaseProfile{p_t1});
        auto *const w0 =
            threads.spawn("dlpi/hop-w0", hop_w0_routine, c.as_ptr_mut(), BaseProfile{p_w0});
        ASSERT_TRUE(t2 != nullptr && t1 != nullptr && w0 != nullptr, "spawned 3-hop threads");

        auto _ = t2->resume();
        ASSERT_TRUE(wait_until([&] { return c->t2_holds_m1.load(std::memory_order_acquire); }),
                    "T2 holds M1");
        _ = t1->resume();
        ASSERT_TRUE(wait_until([&] {
                        return c->t1_holds_m0.load(std::memory_order_acquire) &&
                               OwnedWaitQueueTestAccess::has_parked(*t1);
                    }),
                    "T1 holds M0 and waits on M1");
        _ = w0->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*w0); }),
                    "W0 waits on M0");

        // Override W0 at head of W0 -> M0 -> T1 -> M1 -> T2 to Deadline(3ms, 18ms).
        DeadlineParams const dl_a{to_sched_duration(Milliseconds(3)),
                                  to_sched_duration(Milliseconds(18))};
        w0->override_base_profile(BaseProfile{dl_a});
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*t1).effective.discipline,
                  Discipline::Deadline, "intermediate T1 promoted to Deadline");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*t2).effective.discipline,
                  Discipline::Deadline, "sink T2 promoted to Deadline");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*t2).effective.deadline.deadline,
                  dl_a.deadline, "sink T2 inherited 18 ms deadline across two mutexes");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*t2).effective.weight,
                  task::priority_to_weight(static_cast<usize>(p_t2)) +
                      task::priority_to_weight(static_cast<usize>(p_t1)),
                  "sink T2 still carries T1's Normal weight through mixed chain");

        // Tighten W0 live to Deadline(2ms, 9ms).
        DeadlineParams const dl_b{to_sched_duration(Milliseconds(2)),
                                  to_sched_duration(Milliseconds(9))};
        w0->override_base_profile(BaseProfile{dl_b});
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*t2).effective.deadline.deadline,
                  dl_b.deadline, "sink T2 tightened to 9 ms deadline");

        // Demote W0 back to Normal(p_w0).
        w0->override_base_profile(BaseProfile{p_w0});
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*t1).effective.discipline,
                  Discipline::Normal, "intermediate T1 returned to Normal");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*t2).effective.discipline,
                  Discipline::Normal, "sink T2 returned to Normal");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*t2).effective.weight,
                  task::priority_to_weight(static_cast<usize>(p_t2)) +
                      task::priority_to_weight(static_cast<usize>(p_t1)) +
                      task::priority_to_weight(static_cast<usize>(p_w0)),
                  "sink T2 restored exact three-thread Normal weight sum");

        threads.finish();
    }

    KTEST(DeadlinePi, UnownedQueueConservesWaiterLagUntilOwnerAssigned) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs to run beside an owner spinning as Deadline");
        }
        auto c = ustl::Box<UnownedQueueCase>::adopt(new (mm::ALLOC_KERNEL) UnownedQueueCase{});
        ASSERT_TRUE(c != nullptr, "allocated unowned queue case");
        SpinFlag owner_spin{};
        ktest::ThreadGroup threads{[&] { owner_spin.stop.store(true, std::memory_order_release); }};
        // Apart from the owner, which has to outlive every wait on its queue.
        ktest::ThreadGroup waiters{[&] {
            auto _ = c->queue.assign_owner(nullptr);
            auto _ = c->queue.wake_threads(1, OwnedWaitQueue::default_wake_hook(),
                                           OwnedWaitQueue::WakeOption::None);
        }};

        DeadlineParams const w_dl{to_sched_duration(Milliseconds(6)),
                                  to_sched_duration(Milliseconds(60))};
        auto *const waiter = waiters.spawn("dlpi/unowned-w", unowned_waiter_routine, c.as_ptr_mut(),
                                           BaseProfile{w_dl});
        ASSERT_NONNULL(waiter, "spawned deadline waiter");
        auto _ = waiter->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*waiter); }),
                    "waiter parked on unowned queue");
        EXPECT_EQ(OwnedWaitQueueTestAccess::effective_profile(c->queue).discipline,
                  Discipline::Deadline,
                  "unowned queue reports Discipline::Deadline effective profile");

        auto const waiter_finish = SchedulerTestAccess::deadline_state(*waiter).finish_time;

        // Wait 8 ms with no owner, then assign a Normal owner and verify it inherits the urgent
        // deadline and positive budget conserved by the unowned queue sink.
        _ = Thread::Current::sleep_for(Milliseconds(8), task::Interruptible::No);

        auto *const owner = threads.spawn("dlpi/late-owner", spin_worker, &owner_spin,
                                          BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY)});
        ASSERT_NONNULL(owner, "spawned late owner");
        _ = owner->resume();
        ASSERT_TRUE(wait_until([&] { return owner_spin.started.load(std::memory_order_acquire); }),
                    "late owner running");

        EXPECT_EQ(c->queue.assign_owner(owner), Status::Ok, "assigned late owner");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.discipline,
                  Discipline::Deadline, "late owner promoted to Deadline");
        auto const owner_dl = SchedulerTestAccess::deadline_state(*owner);
        EXPECT_LE(owner_dl.finish_time.raw(), waiter_finish.raw(),
                  "late owner inherited waiter's urgent finish_time");
        EXPECT_GT(owner_dl.time_slice_ns.raw(), to_sched_duration(Milliseconds(4)).raw(),
                  "unowned queue conserved waiter's unspent budget across 8 ms wait");

        EXPECT_EQ(c->queue.assign_owner(nullptr), Status::Ok, "cleared owner");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.discipline,
                  Discipline::Normal, "owner returned to Normal on disown");

        auto const woke = c->queue.wake_threads(1, OwnedWaitQueue::default_wake_hook(),
                                                OwnedWaitQueue::WakeOption::None);
        EXPECT_EQ(woke, 1u, "woke waiter");
        waiters.finish();
        threads.finish();
    }

    KTEST(DeadlinePi, WaitQueueOrdersDeadlineWaitersAheadOfNormalAndByEdf) {
        auto queue = ustl::Box<task::WaitQueue>::adopt(new (mm::ALLOC_KERNEL) task::WaitQueue{});
        ASSERT_TRUE(queue != nullptr, "allocated plain WaitQueue");

        std::atomic<u32> seq{0};
        WaitOrderEntry norm_entry{.queue = queue.as_ptr_mut(), .counter = &seq};
        WaitOrderEntry slow_dl_entry{.queue = queue.as_ptr_mut(), .counter = &seq};
        WaitOrderEntry fast_dl_entry{.queue = queue.as_ptr_mut(), .counter = &seq};
        ktest::ThreadGroup threads{[&] {
            while (wake_first(*queue)) {
            }
        }};

        auto *const t_norm = threads.spawn("dlpi/wq-norm", wait_order_routine, &norm_entry,
                                           BaseProfile{static_cast<i32>(task::HIGHEST_PRIORITY)});
        auto *const t_slow_dl =
            threads.spawn("dlpi/wq-dl80", wait_order_routine, &slow_dl_entry,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(2)),
                                                     to_sched_duration(Milliseconds(80))}});
        auto *const t_fast_dl =
            threads.spawn("dlpi/wq-dl15", wait_order_routine, &fast_dl_entry,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(2)),
                                                     to_sched_duration(Milliseconds(15))}});
        ASSERT_TRUE(t_norm != nullptr && t_slow_dl != nullptr && t_fast_dl != nullptr,
                    "spawned wait queue trio");

        // Park HIGHEST_PRIORITY Normal first, 80 ms Deadline second, 15 ms Deadline third.
        auto _ = t_norm->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*t_norm); }),
                    "Normal parked");
        _ = t_slow_dl->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*t_slow_dl); }),
                    "80 ms DL parked");
        _ = t_fast_dl->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*t_fast_dl); }),
                    "15 ms DL parked");

        for (usize i = 0; i < 3; ++i) {
            EXPECT_TRUE(wake_first(*queue), "a waiter to wake");
            ASSERT_TRUE(wait_until([&] { return seq.load(std::memory_order_acquire) == i + 1; }),
                        "waiter woke in sequence");
        }

        threads.finish();

        EXPECT_EQ(fast_dl_entry.woke_order.load(std::memory_order_acquire), 1u,
                  "15 ms Deadline waiter wakes first despite arriving last");
        EXPECT_EQ(slow_dl_entry.woke_order.load(std::memory_order_acquire), 2u,
                  "80 ms Deadline waiter wakes second ahead of HIGHEST_PRIORITY Normal");
        EXPECT_EQ(norm_entry.woke_order.load(std::memory_order_acquire), 3u,
                  "HIGHEST_PRIORITY Normal waiter wakes after all Deadline waiters");
    }

    KTEST(DeadlinePi, RwLockWriterInheritsDeadlineFromReaderAndWriterWaiters) {
        auto c = ustl::Box<RwLockPiCase>::adopt(new (mm::ALLOC_KERNEL) RwLockPiCase{});
        ASSERT_TRUE(c != nullptr, "allocated RwLock PI case");
        ktest::ThreadGroup threads{[&] { c->release_writer.signal(); }};

        auto *const owner = threads.spawn("dlpi/rw-owner", rw_writer_owner_routine, c.as_ptr_mut(),
                                          BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY)});
        ASSERT_NONNULL(owner, "spawned rwlock writer owner");
        auto _ = owner->resume();
        ASSERT_TRUE(wait_until([&] { return c->writer_holding.load(std::memory_order_acquire); }),
                    "owner holds RwLock exclusively");

        DeadlineParams const reader_dl{to_sched_duration(Milliseconds(3)),
                                       to_sched_duration(Milliseconds(30))};
        DeadlineParams const writer_dl{to_sched_duration(Milliseconds(2)),
                                       to_sched_duration(Milliseconds(10))};

        auto *const reader = threads.spawn("dlpi/rw-reader", rw_reader_contender_routine,
                                           c.as_ptr_mut(), BaseProfile{reader_dl});
        auto *const contender = threads.spawn("dlpi/rw-writer", rw_writer_contender_routine,
                                              c.as_ptr_mut(), BaseProfile{writer_dl});
        ASSERT_TRUE(reader != nullptr && contender != nullptr, "spawned rwlock contenders");

        _ = reader->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*reader); }),
                    "deadline reader parked on RwLock");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.discipline,
                  Discipline::Deadline, "RwLock writer inherited Deadline from shared reader");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.deadline.deadline,
                  reader_dl.deadline, "RwLock writer inherited 30 ms deadline");

        _ = contender->resume();
        ASSERT_TRUE(wait_until([&] { return OwnedWaitQueueTestAccess::has_parked(*contender); }),
                    "deadline writer contender parked on RwLock");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.deadline.deadline,
                  writer_dl.deadline, "RwLock writer tightened to 10 ms deadline");

        threads.finish();
    }
} // namespace
} // namespace ours
