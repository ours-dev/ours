/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// RwLockStress.ReadersWritersAndConcurrentFaults:
//   1. Hammers one sync::RwLock with concurrent readers and writers across
//      multiple CPUs to verify reader/writer exclusion, invariant visibility,
//      and absence of lost wakeups.
//   2. Hammers one shared VmAspace with concurrent same-VA page faults racing
//      against exclusive protect() toggles and shared find_mapping() lookups.
//
// RwLockStress.AWriterInALoopDoesNotStarveAReader: one thread takes the lock
// exclusively again and again while another takes it shared, and counts how
// many of the writer's holds each of its acquisitions sat through.
//
// RwLockStress.AReaderInALoopDoesNotStarveAWriter: the other way round. Threads
// take the lock shared again and again while one takes it exclusively.
#include <ours/arch/aspace_layout.hpp>
#include <ours/cpu.hpp>
#include <ours/lockdep.hpp>
#include <ours/mm/alloc_flags.hpp>
#include <ours/mm/vm_area.hpp>
#include <ours/mm/vm_aspace.hpp>
#include <ours/mm/vm_fault.hpp>
#include <ours/mm/vm_mapping.hpp>
#include <ours/mm/vm_object_paged.hpp>
#include <ours/sync/rwlock.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <atomic>

#include <arch/spin_hint.hpp>
#include <heap/new.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>
#include <ustl/rc.hpp>

namespace ours {
namespace {
    constexpr usize LOCK_ROUNDS = 8000;
    constexpr usize FAULT_ROUNDS = 40;
    constexpr usize FAULT_PAGES = 32;
    constexpr usize FAULT_BYTES = FAULT_PAGES * PAGE_SIZE;
    constexpr auto STUCK_AFTER = Seconds(20);
    constexpr auto POLL_INTERVAL = Milliseconds(10);
    constexpr usize STARVE_READS = 200;
    constexpr usize STARVE_WRITES = 200;
    constexpr usize LOOPING_READERS = 2;
    /// How long each hold of a looping thread lasts.
    constexpr auto STARVE_HOLD = Microseconds(20);
    /// A reader given the lock at the writer's release sits through one hold,
    /// and a few more if an interrupt comes between its count and its request.
    constexpr usize STARVE_LATE_AFTER = 4;

    struct RwState final {
        lockdep::Lock<sync::RwLock> lock{lockdep::lock_class<struct RwLockStressLock>()};
        usize value_a = 0;
        usize value_b = 0;
        std::atomic<usize> active_readers{0};
        std::atomic<usize> active_writers{0};
        std::atomic<usize> violations{0};
        std::atomic<usize> finished{0};
        usize rounds = LOCK_ROUNDS;
    };

    auto reader_worker(void *const raw) -> i32 {
        auto &state = *static_cast<RwState *>(raw);
        for (usize i = 0; i < state.rounds; ++i) {
            SharedGuard guard{state.lock};
            state.active_readers.fetch_add(1, std::memory_order_relaxed);
            if (state.active_writers.load(std::memory_order_relaxed) != 0) {
                state.violations.fetch_add(1, std::memory_order_relaxed);
            }
            auto const a = state.value_a;
            auto const b = state.value_b;
            if (a != b) {
                state.violations.fetch_add(1, std::memory_order_relaxed);
            }
            state.active_readers.fetch_sub(1, std::memory_order_relaxed);
        }
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto writer_worker(void *const raw) -> i32 {
        auto &state = *static_cast<RwState *>(raw);
        for (usize i = 0; i < state.rounds; ++i) {
            Guard guard{state.lock};
            auto const prev_writers = state.active_writers.fetch_add(1, std::memory_order_relaxed);
            if (prev_writers != 0 || state.active_readers.load(std::memory_order_relaxed) != 0) {
                state.violations.fetch_add(1, std::memory_order_relaxed);
            }
            auto const next = state.value_a + 1;
            state.value_a = next;
            for (usize k = 0; k < 16; ++k) {
                arch::spin_hint();
            }
            state.value_b = next;
            state.active_writers.fetch_sub(1, std::memory_order_relaxed);
        }
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    struct StarveState final {
        lockdep::Lock<sync::RwLock> lock{lockdep::lock_class<struct RwLockStarveLock>()};
        std::atomic<usize> holds{0};
        std::atomic<usize> late{0};
        std::atomic<usize> finished{0};
        std::atomic<bool> stop{false};
    };

    auto spin_for(Microseconds const duration) -> void {
        auto const until = time::SteadyClock::now() + duration;
        while (time::SteadyClock::now() < until) {
            arch::spin_hint();
        }
    }

    auto looping_writer(void *const raw) -> i32 {
        auto &state = *static_cast<StarveState *>(raw);
        // A starved reader never says stop, so the loop has an end of its own.
        auto const started = time::SteadyClock::now();
        while (!state.stop.load(std::memory_order_acquire) &&
               time::SteadyClock::now() - started < STUCK_AFTER / 4) {
            Guard guard{state.lock};
            spin_for(STARVE_HOLD);
            state.holds.fetch_add(1, std::memory_order_relaxed);
        }
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto counting_reader(void *const raw) -> i32 {
        auto &state = *static_cast<StarveState *>(raw);
        while (state.holds.load(std::memory_order_relaxed) == 0) {
            arch::spin_hint();
        }
        for (usize i = 0; i < STARVE_READS; ++i) {
            auto const before = state.holds.load(std::memory_order_relaxed);
            {
                SharedGuard guard{state.lock};
                auto const sat_through = state.holds.load(std::memory_order_relaxed) - before;
                if (sat_through > STARVE_LATE_AFTER) {
                    state.late.fetch_add(1, std::memory_order_relaxed);
                }
            }
            // Away long enough for the writer to have the lock again.
            spin_for(STARVE_HOLD);
        }
        state.stop.store(true, std::memory_order_release);
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto looping_reader(void *const raw) -> i32 {
        auto &state = *static_cast<StarveState *>(raw);
        // A starved writer never says stop, so the loop has an end of its own.
        auto const started = time::SteadyClock::now();
        while (!state.stop.load(std::memory_order_acquire) &&
               time::SteadyClock::now() - started < STUCK_AFTER / 4) {
            SharedGuard guard{state.lock};
            spin_for(STARVE_HOLD);
            state.holds.fetch_add(1, std::memory_order_relaxed);
        }
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto counting_writer(void *const raw) -> i32 {
        auto &state = *static_cast<StarveState *>(raw);
        while (state.holds.load(std::memory_order_relaxed) == 0) {
            arch::spin_hint();
        }
        for (usize i = 0; i < STARVE_WRITES; ++i) {
            auto const before = state.holds.load(std::memory_order_relaxed);
            {
                Guard guard{state.lock};
                auto const sat_through = state.holds.load(std::memory_order_relaxed) - before;
                if (sat_through > STARVE_LATE_AFTER) {
                    state.late.fetch_add(1, std::memory_order_relaxed);
                }
            }
            // Away long enough for the readers to have the lock again.
            spin_for(STARVE_HOLD);
        }
        state.stop.store(true, std::memory_order_release);
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    struct FaultStressState final {
        mm::VmAspace *aspace = nullptr;
        VirtAddr base{};
        std::atomic<usize> finished{0};
        std::atomic<usize> errors{0};
        std::atomic<bool> stop_writer{false};
    };

    auto same_va_faulter(void *const raw) -> i32 {
        auto &state = *static_cast<FaultStressState *>(raw);
        auto const write_cause = mm::VmFault::Cause::Write | mm::VmFault::Cause::User;
        auto const read_cause = mm::VmFault::Cause::User;
        for (usize r = 0; r < FAULT_ROUNDS; ++r) {
            for (usize p = 0; p < FAULT_PAGES; ++p) {
                auto const va = state.base + p * PAGE_SIZE;
                auto const st = state.aspace->soft_fault(va, read_cause);
                if (st != Status::Ok && st != Status::AccessDenied) {
                    state.errors.fetch_add(1, std::memory_order_relaxed);
                }
                auto const wst = state.aspace->soft_fault(va, write_cause);
                if (wst != Status::Ok && wst != Status::AccessDenied) {
                    state.errors.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    auto protect_toggler(void *const raw) -> i32 {
        auto &state = *static_cast<FaultStressState *>(raw);
        auto const ro = mm::MmuFlags::Readable | mm::MmuFlags::User;
        auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
        auto root = state.aspace->root_vma();
        usize iter = 0;
        while (!state.stop_writer.load(std::memory_order_acquire)) {
            auto flags = rw;
            if ((iter & 1) == 0) {
                flags = ro;
            }
            auto const st = root->protect(state.base, FAULT_BYTES, flags);
            if (st != Status::Ok) {
                state.errors.fetch_add(1, std::memory_order_relaxed);
            }
            ustl::Arc<mm::VmMapping> found;
            if (state.aspace->find_mapping(state.base, &found) != Status::Ok || !found) {
                state.errors.fetch_add(1, std::memory_order_relaxed);
            }
            iter += 1;
        }
        auto _ = root->protect(state.base, FAULT_BYTES, rw);
        state.finished.fetch_add(1, std::memory_order_release);
        return 0;
    }

    KTEST(RwLockStress, ReadersWritersAndConcurrentFaults) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }

        // Part 1: RwLock exclusion and wakeup liveness under 2 readers + 2 writers.
        {
            auto *const state = new (mm::ALLOC_KERNEL) RwState{};
            ASSERT_NONNULL(state, "allocate RwState");
            constexpr usize NUM_WORKERS = 4;
            task::Thread *threads[NUM_WORKERS] = {};
            for (usize i = 0; i < NUM_WORKERS; ++i) {
                auto fn = &reader_worker;
                if (i >= 2) {
                    fn = &writer_worker;
                }
                threads[i] =
                    task::Thread::spawn("rwlock-stress", fn, state, task::DEFAULT_PRIORITY);
                ASSERT_NONNULL(threads[i], "spawn rwlock worker");
                threads[i]->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i % num_cpus)));
                auto _ = threads[i]->resume();
            }

            auto const started = time::SteadyClock::now();
            while (state->finished.load(std::memory_order_acquire) < NUM_WORKERS &&
                   time::SteadyClock::now() - started < STUCK_AFTER) {
                auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
            auto const done = state->finished.load(std::memory_order_acquire);
            EXPECT_TRUE(done == NUM_WORKERS, "all 4 RwLock stress workers finish without hang");
            if (done == NUM_WORKERS) {
                for (auto *const t: threads) {
                    i32 rc = 0;
                    auto _ = t->join(&rc, time::Deadline::infinite());
                }
                EXPECT_TRUE(state->violations.load(std::memory_order_relaxed) == 0 &&
                                state->value_a == 2 * LOCK_ROUNDS &&
                                state->value_b == 2 * LOCK_ROUNDS,
                            "RwLock preserved mutual exclusion and lost zero writer increments");
                delete state;
            }
        }

        // Part 2: Concurrent same-VA page faults racing with exclusive protect().
        {
            ustl::Arc<mm::VmAspace> aspace;
            ASSERT_TRUE(mm::VmAspace::create(USER_ASPACE_BASE, USER_ASPACE_RESTRICTED_SIZE,
                                             mm::VmasKind::User, mm::VmasFlags::None,
                                             "rwlock-fault-stress", &aspace) == Status::Ok,
                        "create scratch user aspace");

            ustl::Arc<mm::VmObjectPaged> vmo;
            ASSERT_TRUE(mm::VmObjectPaged::create(mm::ALLOC_USER, FAULT_BYTES, mm::VmoFlags::Lazy,
                                                  &vmo) == Status::Ok,
                        "create lazy VMO");

            auto const rw = mm::MmuFlags::Readable | mm::MmuFlags::Writable | mm::MmuFlags::User;
            auto mapped = aspace->root_vma()->map_vmo(VirtAddr::Anywhere, FAULT_BYTES, 0, rw,
                                                      mm::VmaFlags::PermMask, vmo,
                                                      mm::MapOptions::Lazy, "stress-vmo");
            ASSERT_TRUE(mapped.is_ok(), "map stress VMO");

            auto *const fstate = new (mm::ALLOC_KERNEL) FaultStressState{};
            ASSERT_NONNULL(fstate, "allocate FaultStressState");
            fstate->aspace = aspace.as_ptr_mut();
            fstate->base = mapped.unwrap()->base();

            task::Thread *f0 =
                task::Thread::spawn("fault-r0", same_va_faulter, fstate, task::DEFAULT_PRIORITY);
            task::Thread *f1 =
                task::Thread::spawn("fault-r1", same_va_faulter, fstate, task::DEFAULT_PRIORITY);
            task::Thread *wr =
                task::Thread::spawn("fault-wr", protect_toggler, fstate, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(f0, "spawn faulter 0");
            ASSERT_NONNULL(f1, "spawn faulter 1");
            ASSERT_NONNULL(wr, "spawn protect writer");

            f0->set_cpu_affinity_hard(CpuMask::of(CpuNum{0}));
            f1->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(1 % num_cpus)));
            wr->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(2 % num_cpus)));
            auto _ = f0->resume();
            _ = f1->resume();
            _ = wr->resume();

            auto const started = time::SteadyClock::now();
            while (fstate->finished.load(std::memory_order_acquire) < 2 &&
                   time::SteadyClock::now() - started < STUCK_AFTER) {
                auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
            fstate->stop_writer.store(true, std::memory_order_release);
            while (fstate->finished.load(std::memory_order_acquire) < 3 &&
                   time::SteadyClock::now() - started < STUCK_AFTER) {
                auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
            }
            auto const done = fstate->finished.load(std::memory_order_acquire);
            EXPECT_TRUE(done == 3, "concurrent faulters and protect writer finish without hang");
            if (done == 3) {
                i32 rc = 0;
                _ = f0->join(&rc, time::Deadline::infinite());
                _ = f1->join(&rc, time::Deadline::infinite());
                _ = wr->join(&rc, time::Deadline::infinite());
                EXPECT_TRUE(fstate->errors.load(std::memory_order_relaxed) == 0,
                            "concurrent same-VA faults racing protect() produce zero errors");
                delete fstate;
            }
            _ = aspace->destroy();
        }
    }

    KTEST(RwLockStress, AWriterInALoopDoesNotStarveAReader) {
        if (Cpu::num_online_cpus() < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }

        auto *const state = new (mm::ALLOC_KERNEL) StarveState{};
        ASSERT_NONNULL(state, "allocate StarveState");
        task::Thread *const writer =
            task::Thread::spawn("rwlock-writer", looping_writer, state, task::DEFAULT_PRIORITY);
        task::Thread *const reader =
            task::Thread::spawn("rwlock-reader", counting_reader, state, task::DEFAULT_PRIORITY);
        ASSERT_NONNULL(writer, "spawn the writer");
        ASSERT_NONNULL(reader, "spawn the reader");
        writer->set_cpu_affinity_hard(CpuMask::of(CpuNum{0}));
        reader->set_cpu_affinity_hard(CpuMask::of(CpuNum{1}));
        auto _ = writer->resume();
        _ = reader->resume();

        auto const started = time::SteadyClock::now();
        while (state->finished.load(std::memory_order_acquire) < 2 &&
               time::SteadyClock::now() - started < STUCK_AFTER) {
            _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        ASSERT_TRUE(state->finished.load(std::memory_order_acquire) == 2,
                    "the reader and the writer finish");
        i32 rc = 0;
        _ = writer->join(&rc, time::Deadline::infinite());
        _ = reader->join(&rc, time::Deadline::infinite());

        auto const late = state->late.load(std::memory_order_relaxed);
        log::info("rwlock-starve: {} of {} shared acquisitions sat through more than {} holds",
                  late, STARVE_READS, STARVE_LATE_AFTER);
        EXPECT_TRUE(late <= STARVE_READS / 10,
                    "a reader is given the lock at the writer's next release");
        delete state;
    }

    KTEST(RwLockStress, AReaderInALoopDoesNotStarveAWriter) {
        auto const num_cpus = Cpu::num_online_cpus();
        if (num_cpus < 2) {
            KTEST_SKIP("needs at least two online CPUs");
        }
        // The writer and each reader have a CPU of their own.
        usize num_readers = LOOPING_READERS;
        if (num_cpus <= LOOPING_READERS) {
            num_readers = num_cpus - 1;
        }

        auto *const state = new (mm::ALLOC_KERNEL) StarveState{};
        ASSERT_NONNULL(state, "allocate StarveState");
        task::Thread *threads[LOOPING_READERS + 1] = {};
        auto const num_threads = num_readers + 1;
        for (usize i = 0; i < num_threads; ++i) {
            auto fn = &looping_reader;
            if (i == 0) {
                fn = &counting_writer;
            }
            threads[i] = task::Thread::spawn("rwlock-starve", fn, state, task::DEFAULT_PRIORITY);
            ASSERT_NONNULL(threads[i], "spawn a starvation worker");
            threads[i]->set_cpu_affinity_hard(CpuMask::of(static_cast<CpuNum>(i)));
            auto _ = threads[i]->resume();
        }

        auto const started = time::SteadyClock::now();
        while (state->finished.load(std::memory_order_acquire) < num_threads &&
               time::SteadyClock::now() - started < STUCK_AFTER) {
            auto _ = task::Thread::Current::sleep_for(POLL_INTERVAL, task::Interruptible::No);
        }
        ASSERT_TRUE(state->finished.load(std::memory_order_acquire) == num_threads,
                    "the writer and the readers finish");
        for (usize i = 0; i < num_threads; ++i) {
            i32 rc = 0;
            auto _ = threads[i]->join(&rc, time::Deadline::infinite());
        }

        auto const late = state->late.load(std::memory_order_relaxed);
        log::info("rwlock-starve: {} of {} exclusive acquisitions sat through more than {} holds",
                  late, STARVE_WRITES, STARVE_LATE_AFTER);
        EXPECT_TRUE(late <= STARVE_WRITES / 10, "no new reader gets in ahead of a waiting writer");
        delete state;
    }
} // namespace
} // namespace ours
