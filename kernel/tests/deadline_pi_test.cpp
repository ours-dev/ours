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
        auto *const hog = Thread::spawn("dlpi/hog", spin_worker, &hog_flag,
                                        BaseProfile{static_cast<i32>(task::HIGHEST_PRIORITY)});
        ASSERT_NONNULL(hog, "spawned HIGHEST_PRIORITY hog");
        hog->set_cpu_affinity_hard(CpuMask::of(remote));
        auto _ = hog->resume();
        ASSERT_TRUE(wait_until([&] { return hog_flag.started.load(std::memory_order_acquire); }),
                    "hog spinning on remote CPU");

        SpinFlag target_flag{};
        auto *const target = Thread::spawn("dlpi/override-target", spin_worker, &target_flag,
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

        target_flag.stop.store(true, std::memory_order_release);
        hog_flag.stop.store(true, std::memory_order_release);
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        EXPECT_EQ(hog->join(nullptr, join_dl), Status::Ok, "hog joined");
        EXPECT_EQ(target->join(nullptr, join_dl), Status::Ok, "target joined");
        self->set_cpu_affinity_hard(cpu_all_mask());
    }

    KTEST(DeadlinePi, NormalMutexOwnerInheritsDeadlinePreemptsHeavyNormalAndRestoresFair) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs to drive contended priority-inversion scenario");
        }
        auto const here = Cpu::id();
        auto const remote = pick_test_cpu(here);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        auto *const state = new (mm::ALLOC_KERNEL) InversionCase{};
        ASSERT_NONNULL(state, "allocated inversion case");

        auto *const owner = Thread::spawn("dlpi/low-owner", low_owner_routine, state,
                                          BaseProfile{static_cast<i32>(task::LOWEST_PRIORITY)});
        ASSERT_NONNULL(owner, "spawned low owner");
        owner->set_cpu_affinity_hard(CpuMask::of(remote));
        auto _ = owner->resume();
        ASSERT_TRUE(wait_until([&] { return state->owner_locked.load(std::memory_order_acquire); }),
                    "low owner acquired mutex");

        // Start a HIGHEST_PRIORITY Normal hog on |remote| to starve |owner| unless PI promotes it.
        SpinFlag hog_flag{};
        auto *const hog = Thread::spawn("dlpi/med-hog", spin_worker, &hog_flag,
                                        BaseProfile{static_cast<i32>(task::HIGHEST_PRIORITY)});
        ASSERT_NONNULL(hog, "spawned hog");
        hog->set_cpu_affinity_hard(CpuMask::of(remote));
        _ = hog->resume();
        ASSERT_TRUE(wait_until([&] { return hog_flag.started.load(std::memory_order_acquire); }),
                    "hog running on remote");

        // Contend on |mutex| from a Deadline waiter pinned to |remote|.
        DeadlineParams const urgent_dl{to_sched_duration(Milliseconds(3)),
                                       to_sched_duration(Milliseconds(10))};
        auto *const waiter = Thread::spawn("dlpi/urgent-waiter", urgent_waiter_routine, state,
                                           BaseProfile{urgent_dl});
        ASSERT_NONNULL(waiter, "spawned urgent waiter");
        waiter->set_cpu_affinity_hard(CpuMask::of(remote));
        _ = waiter->resume();
        ASSERT_TRUE(wait_until([&] { return waiter->is_state_parked(); }),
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

        hog_flag.stop.store(true, std::memory_order_release);
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        EXPECT_EQ(hog->join(nullptr, join_dl), Status::Ok, "hog joined");
        EXPECT_EQ(waiter->join(nullptr, join_dl), Status::Ok, "waiter joined");
        EXPECT_EQ(owner->join(nullptr, join_dl), Status::Ok, "owner joined");
        EXPECT_TRUE(SchedulerTestAccess::accounting_matches(remote),
                    "remote CPU accounting clean after cross-discipline PI");

        delete state;
        self->set_cpu_affinity_hard(cpu_all_mask());
    }

    KTEST(DeadlinePi, SplitDeductsOwnerConsumedBudgetFromWaiterSlice) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs for deterministic owner burn measurement");
        }
        auto const here = Cpu::id();
        auto const remote = pick_test_cpu(here);
        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(here));

        auto *const state = new (mm::ALLOC_KERNEL) BudgetConservationCase{};
        ASSERT_NONNULL(state, "allocated budget case");
        state->waiter_initial_capacity = to_sched_duration(Milliseconds(14));

        auto *const owner = Thread::spawn("dlpi/burn-owner", burn_owner_routine, state,
                                          BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY)});
        ASSERT_NONNULL(owner, "spawned owner");
        owner->set_cpu_affinity_hard(CpuMask::of(remote));
        auto _ = owner->resume();
        ASSERT_TRUE(wait_until([&] { return state->owner_locked.load(std::memory_order_acquire); }),
                    "owner holding mutex");

        DeadlineParams const w_params{state->waiter_initial_capacity,
                                      to_sched_duration(Milliseconds(100))};
        auto *const waiter = Thread::spawn("dlpi/budget-waiter", budget_waiter_routine, state,
                                           BaseProfile{w_params});
        ASSERT_NONNULL(waiter, "spawned deadline waiter");
        waiter->set_cpu_affinity_hard(CpuMask::of(remote));
        _ = waiter->resume();
        ASSERT_TRUE(wait_until([&] { return waiter->is_state_parked(); }),
                    "deadline waiter blocked on mutex");

        state->burn_now.store(true, std::memory_order_release);
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        EXPECT_EQ(owner->join(nullptr, join_dl), Status::Ok, "owner joined");
        EXPECT_EQ(waiter->join(nullptr, join_dl), Status::Ok, "waiter joined");

        // Owner burned ~5 ms of waiter's 14 ms capacity before split; waiter must receive strictly
        // less than 11 ms rather than an uncharged 14 ms replenishment.
        EXPECT_GT(state->waiter_slice_after_acquire.raw(), 0,
                  "waiter retained positive remaining budget");
        EXPECT_LT(state->waiter_slice_after_acquire.raw(),
                  to_sched_duration(Milliseconds(11)).raw(),
                  "owner's 5 ms CPU execution was deducted from waiter's slice upon split");

        delete state;
        self->set_cpu_affinity_hard(cpu_all_mask());
    }

    KTEST(DeadlinePi, MultiWaiterMinDeadlineTightensOnJoinAndLoosensOnTimeout) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs to run beside an owner spinning as Deadline");
        }
        auto *const queue = new (mm::ALLOC_KERNEL) OwnedWaitQueue{};
        ASSERT_NONNULL(queue, "allocated owned wait queue");

        SpinFlag owner_spin{};
        auto *const owner = Thread::spawn("dlpi/min-owner", spin_worker, &owner_spin,
                                          BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY)});
        ASSERT_NONNULL(owner, "spawned owner");
        auto _ = owner->resume();
        ASSERT_TRUE(wait_until([&] { return owner_spin.started.load(std::memory_order_acquire); }),
                    "owner running");

        DeadlineParams const loose_dl{to_sched_duration(Milliseconds(4)),
                                      to_sched_duration(Milliseconds(80))};
        DeadlineParams const tight_dl{to_sched_duration(Milliseconds(2)),
                                      to_sched_duration(Milliseconds(12))};

        TimedQueueWaiter w_loose{.queue = queue, .owner = owner, .timeout = Seconds(5)};
        TimedQueueWaiter w_tight{.queue = queue, .owner = owner, .timeout = Milliseconds(15)};

        auto *const t_loose =
            Thread::spawn("dlpi/w-loose", timed_owq_routine, &w_loose, BaseProfile{loose_dl});
        auto *const t_tight =
            Thread::spawn("dlpi/w-tight", timed_owq_routine, &w_tight, BaseProfile{tight_dl});
        ASSERT_TRUE(t_loose != nullptr && t_tight != nullptr, "spawned waiters");

        _ = t_loose->resume();
        ASSERT_TRUE(wait_until([&] { return t_loose->is_state_parked(); }), "loose waiter parked");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.deadline.deadline,
                  loose_dl.deadline, "owner inherited 80 ms deadline");

        _ = t_tight->resume();
        ASSERT_TRUE(wait_until([&] { return t_tight->is_state_parked(); }), "tight waiter parked");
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

        owner_spin.stop.store(true, std::memory_order_release);
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        EXPECT_EQ(t_tight->join(nullptr, join_dl), Status::Ok, "tight waiter joined");
        EXPECT_EQ(t_loose->join(nullptr, join_dl), Status::Ok, "loose waiter joined");
        EXPECT_EQ(owner->join(nullptr, join_dl), Status::Ok, "owner joined");
        delete queue;
    }

    KTEST(DeadlinePi, UpstreamBaseProfileOverridePropagatesAcrossThreeHopChain) {
        auto *const c = new (mm::ALLOC_KERNEL) ThreeHopCase{};
        ASSERT_NONNULL(c, "allocated 3-hop case");

        auto const p_t2 = static_cast<i32>(task::DEFAULT_PRIORITY);
        auto const p_t1 = static_cast<i32>(task::DEFAULT_PRIORITY + 2);
        auto const p_w0 = static_cast<i32>(task::DEFAULT_PRIORITY + 4);

        auto *const t2 = Thread::spawn("dlpi/hop-t2", hop_t2_routine, c, BaseProfile{p_t2});
        auto *const t1 = Thread::spawn("dlpi/hop-t1", hop_t1_routine, c, BaseProfile{p_t1});
        auto *const w0 = Thread::spawn("dlpi/hop-w0", hop_w0_routine, c, BaseProfile{p_w0});
        ASSERT_TRUE(t2 != nullptr && t1 != nullptr && w0 != nullptr, "spawned 3-hop threads");

        auto _ = t2->resume();
        ASSERT_TRUE(wait_until([&] { return c->t2_holds_m1.load(std::memory_order_acquire); }),
                    "T2 holds M1");
        _ = t1->resume();
        ASSERT_TRUE(wait_until([&] {
                        return c->t1_holds_m0.load(std::memory_order_acquire) &&
                               t1->is_state_parked();
                    }),
                    "T1 holds M0 and waits on M1");
        _ = w0->resume();
        ASSERT_TRUE(wait_until([&] { return w0->is_state_parked(); }), "W0 waits on M0");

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

        c->m1_release.signal();
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        EXPECT_EQ(t2->join(nullptr, join_dl), Status::Ok, "T2 joined");
        EXPECT_EQ(t1->join(nullptr, join_dl), Status::Ok, "T1 joined");
        EXPECT_EQ(w0->join(nullptr, join_dl), Status::Ok, "W0 joined");
        delete c;
    }

    KTEST(DeadlinePi, UnownedQueueConservesWaiterLagUntilOwnerAssigned) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs two online CPUs to run beside an owner spinning as Deadline");
        }
        auto *const c = new (mm::ALLOC_KERNEL) UnownedQueueCase{};
        ASSERT_NONNULL(c, "allocated unowned queue case");

        DeadlineParams const w_dl{to_sched_duration(Milliseconds(6)),
                                  to_sched_duration(Milliseconds(60))};
        auto *const waiter =
            Thread::spawn("dlpi/unowned-w", unowned_waiter_routine, c, BaseProfile{w_dl});
        ASSERT_NONNULL(waiter, "spawned deadline waiter");
        auto _ = waiter->resume();
        ASSERT_TRUE(wait_until([&] { return waiter->is_state_parked(); }),
                    "waiter parked on unowned queue");
        EXPECT_EQ(OwnedWaitQueueTestAccess::effective_profile(c->queue).discipline,
                  Discipline::Deadline,
                  "unowned queue reports Discipline::Deadline effective profile");

        auto const waiter_finish = SchedulerTestAccess::deadline_state(*waiter).finish_time;

        // Wait 8 ms with no owner, then assign a Normal owner and verify it inherits the urgent
        // deadline and positive budget conserved by the unowned queue sink.
        _ = Thread::Current::sleep_for(Milliseconds(8), task::Interruptible::No);

        SpinFlag owner_spin{};
        auto *const owner = Thread::spawn("dlpi/late-owner", spin_worker, &owner_spin,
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
        owner_spin.stop.store(true, std::memory_order_release);
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        EXPECT_EQ(waiter->join(nullptr, join_dl), Status::Ok, "waiter joined");
        EXPECT_EQ(owner->join(nullptr, join_dl), Status::Ok, "owner joined");
        delete c;
    }

    KTEST(DeadlinePi, WaitQueueOrdersDeadlineWaitersAheadOfNormalAndByEdf) {
        auto *const queue = new (mm::ALLOC_KERNEL) task::WaitQueue{};
        ASSERT_NONNULL(queue, "allocated plain WaitQueue");

        std::atomic<u32> seq{0};
        WaitOrderEntry norm_entry{.queue = queue, .counter = &seq};
        WaitOrderEntry slow_dl_entry{.queue = queue, .counter = &seq};
        WaitOrderEntry fast_dl_entry{.queue = queue, .counter = &seq};

        auto *const t_norm = Thread::spawn("dlpi/wq-norm", wait_order_routine, &norm_entry,
                                           BaseProfile{static_cast<i32>(task::HIGHEST_PRIORITY)});
        auto *const t_slow_dl =
            Thread::spawn("dlpi/wq-dl80", wait_order_routine, &slow_dl_entry,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(2)),
                                                     to_sched_duration(Milliseconds(80))}});
        auto *const t_fast_dl =
            Thread::spawn("dlpi/wq-dl15", wait_order_routine, &fast_dl_entry,
                          BaseProfile{DeadlineParams{to_sched_duration(Milliseconds(2)),
                                                     to_sched_duration(Milliseconds(15))}});
        ASSERT_TRUE(t_norm != nullptr && t_slow_dl != nullptr && t_fast_dl != nullptr,
                    "spawned wait queue trio");

        // Park HIGHEST_PRIORITY Normal first, 80 ms Deadline second, 15 ms Deadline third.
        auto _ = t_norm->resume();
        ASSERT_TRUE(wait_until([&] { return t_norm->is_state_parked(); }), "Normal parked");
        _ = t_slow_dl->resume();
        ASSERT_TRUE(wait_until([&] { return t_slow_dl->is_state_parked(); }), "80 ms DL parked");
        _ = t_fast_dl->resume();
        ASSERT_TRUE(wait_until([&] { return t_fast_dl->is_state_parked(); }), "15 ms DL parked");

        for (usize i = 0; i < 3; ++i) {
            ustl::Option<Thread::UnparkList> batch;
            {
                Guard<sync::ChainSpinLock, lockdep::IrqSave> guard{queue->get_lock()};
                batch = queue->lock_for_notify_one<Thread::UnparkList>(Status::Ok);
            }
            if (batch) {
                Scheduler::unpark_thread(ustl::move(*batch));
            }
            ASSERT_TRUE(wait_until([&] { return seq.load(std::memory_order_acquire) == i + 1; }),
                        "waiter woke in sequence");
        }

        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        EXPECT_EQ(t_fast_dl->join(nullptr, join_dl), Status::Ok, "fast DL joined");
        EXPECT_EQ(t_slow_dl->join(nullptr, join_dl), Status::Ok, "slow DL joined");
        EXPECT_EQ(t_norm->join(nullptr, join_dl), Status::Ok, "normal joined");

        EXPECT_EQ(fast_dl_entry.woke_order.load(std::memory_order_acquire), 1u,
                  "15 ms Deadline waiter wakes first despite arriving last");
        EXPECT_EQ(slow_dl_entry.woke_order.load(std::memory_order_acquire), 2u,
                  "80 ms Deadline waiter wakes second ahead of HIGHEST_PRIORITY Normal");
        EXPECT_EQ(norm_entry.woke_order.load(std::memory_order_acquire), 3u,
                  "HIGHEST_PRIORITY Normal waiter wakes after all Deadline waiters");
        delete queue;
    }

    KTEST(DeadlinePi, RwLockWriterInheritsDeadlineFromReaderAndWriterWaiters) {
        auto *const c = new (mm::ALLOC_KERNEL) RwLockPiCase{};
        ASSERT_NONNULL(c, "allocated RwLock PI case");

        auto *const owner = Thread::spawn("dlpi/rw-owner", rw_writer_owner_routine, c,
                                          BaseProfile{static_cast<i32>(task::DEFAULT_PRIORITY)});
        ASSERT_NONNULL(owner, "spawned rwlock writer owner");
        auto _ = owner->resume();
        ASSERT_TRUE(wait_until([&] { return c->writer_holding.load(std::memory_order_acquire); }),
                    "owner holds RwLock exclusively");

        DeadlineParams const reader_dl{to_sched_duration(Milliseconds(3)),
                                       to_sched_duration(Milliseconds(30))};
        DeadlineParams const writer_dl{to_sched_duration(Milliseconds(2)),
                                       to_sched_duration(Milliseconds(10))};

        auto *const reader =
            Thread::spawn("dlpi/rw-reader", rw_reader_contender_routine, c, BaseProfile{reader_dl});
        auto *const contender =
            Thread::spawn("dlpi/rw-writer", rw_writer_contender_routine, c, BaseProfile{writer_dl});
        ASSERT_TRUE(reader != nullptr && contender != nullptr, "spawned rwlock contenders");

        _ = reader->resume();
        ASSERT_TRUE(wait_until([&] { return reader->is_state_parked(); }),
                    "deadline reader parked on RwLock");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.discipline,
                  Discipline::Deadline, "RwLock writer inherited Deadline from shared reader");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.deadline.deadline,
                  reader_dl.deadline, "RwLock writer inherited 30 ms deadline");

        _ = contender->resume();
        ASSERT_TRUE(wait_until([&] { return contender->is_state_parked(); }),
                    "deadline writer contender parked on RwLock");
        EXPECT_EQ(OwnedWaitQueueTestAccess::profile_of(*owner).effective.deadline.deadline,
                  writer_dl.deadline, "RwLock writer tightened to 10 ms deadline");

        c->release_writer.signal();
        auto const join_dl = time::Deadline::at(time::SteadyClock::now() + TIMEOUT);
        EXPECT_EQ(owner->join(nullptr, join_dl), Status::Ok, "owner joined");
        EXPECT_EQ(reader->join(nullptr, join_dl), Status::Ok, "reader joined");
        EXPECT_EQ(contender->join(nullptr, join_dl), Status::Ok, "contender joined");
        delete c;
    }
} // namespace
} // namespace ours
