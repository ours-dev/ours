/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Rcu.GuardPointerAndSynchronize: sync::RcuReadGuard, sync::RcuPointer, and
// sync::rcu_synchronize() (.agents/tasks/unified-rcu/DESIGN.md). What it checks:
//
//   - the pointer: nothing before publish(), visible via read(guard) and
//     read_protected(), exchange() swaps and returns prior value, retract()
//     clears once and returns nullptr thereafter;
//   - the guard: leaves hardware interrupts ENABLED in thread context, disables
//     preemption across nested guards, preserves IRQ-off state when entered
//     with interrupts already disabled, and delivers a pending local reschedule
//     on guard exit (regression for the inverted-teardown bug);
//   - rcu_synchronize() with no reader returns promptly, twice;
//   - the barrier, once for every online CPU except the writer's: a reader on
//     that CPU (with interrupts ENABLED) holds rcu_synchronize() out until the
//     reader leaves its section;
//   - multi-writer coalescing: four concurrent writers retracting while a
//     reader holds its guard all block until release and all return safely;
//   - the stress: readers on every secondary CPU continuously read objects
//     across publish -> retract -> rcu_synchronize() -> mark-dead rounds with
//     zero use-after-free;
//   - CPU hotplug: with a secondary CPU offline, rcu_synchronize() returns
//     promptly; once back online, a reader there is waited for again.
#include <ours/cpu.hpp>
#include <ours/cpu_hotplug.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/status.hpp>
#include <ours/sync/rcu.hpp>
#include <ours/task/preemption_state.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/clock_source.hpp>

#include <atomic>

#include <arch/auto_interrupt_disabler.hpp>
#include <arch/interrupt.hpp>
#include <arch/spin_hint.hpp>
#include <ktest/ktest.hpp>
#include <logz4/log.hpp>

namespace ours {
namespace {
    using sync::RcuPointer;
    using sync::RcuReadGuard;
    using task::Thread;

    constexpr auto LOST_AFTER = Seconds(5);
    /// How long a reader holds its section after the writer has said it is
    /// about to call synchronize().
    constexpr auto HOLD = Milliseconds(50);
    /// The longest a reader waits for the writer before leaving anyway.
    constexpr auto GIVE_UP = Seconds(2);
    /// Generous bound for an uncontended synchronize() under emulation.
    constexpr auto PROMPT = Milliseconds(500);
    constexpr usize STRESS_ROUNDS = 400;
    /// Spins inside a stress reader so an unsafe writer would mark the object
    /// dead while still in use.
    constexpr usize LOOK_FOR = 2000;

    auto elapsed_since(TimePoint<> const start) -> Duration {
        return time::SteadyClock::now() - start;
    }

    auto spawn_pinned(char const *const name, Thread::StartRoutine const routine, void *const arg,
                      CpuNum const cpu, i32 const priority = task::DEFAULT_PRIORITY) -> Thread * {
        auto *const thread = Thread::spawn(name, routine, arg, priority);
        if (thread == nullptr) {
            return nullptr;
        }
        thread->set_cpu_affinity_hard(CpuMask::of(cpu));
        auto _ = thread->resume();
        return thread;
    }

    auto join_within(Thread *const thread) -> bool {
        return thread != nullptr &&
               thread->join(nullptr, time::Deadline::at(time::SteadyClock::now() + LOST_AFTER)) ==
                   Status::Ok;
    }

    struct Probe {
        std::atomic<bool> alive{false};
    };

    auto check_pointer() -> void {
        RcuPointer<Probe> pointer;
        Probe first;
        Probe second;
        {
            RcuReadGuard const guard;
            EXPECT_NULL(pointer.read(guard), "nothing is found before publish()");
        }
        EXPECT_NULL(pointer.read_protected(), "read_protected() is null before publish()");

        pointer.publish(&first);
        {
            RcuReadGuard const guard;
            EXPECT_TRUE(pointer.read(guard) == &first && pointer.read_protected() == &first,
                        "the object is found under a guard after publish()");
        }

        EXPECT_EQ(pointer.exchange(&second), &first, "exchange() returns the prior object");
        {
            RcuReadGuard const guard;
            EXPECT_EQ(pointer.read(guard), &second, "readers see the exchanged object");
        }

        EXPECT_EQ(pointer.retract(), &second, "retract() answers the object");
        {
            RcuReadGuard const guard;
            EXPECT_NULL(pointer.read(guard), "a reader finds nothing after retract()");
        }
        EXPECT_EQ(pointer.retract(), nullptr, "and a second retract() has nothing");
    }

    auto check_guard() -> void {
        EXPECT_TRUE(!arch::irqs_disabled(), "the command runs with interrupts on");

        auto irqs_off_inside = true;
        auto irqs_off_nested = true;
        auto irqs_off_after_inner = true;
        auto const count_before = Thread::Current::preemption_state().preemption_disabled_count();
        auto count_outer = count_before;
        auto count_inner = count_before;
        auto count_after_inner = count_before;
        {
            RcuReadGuard const outer;
            irqs_off_inside = arch::irqs_disabled();
            count_outer = Thread::Current::preemption_state().preemption_disabled_count();
            {
                RcuReadGuard const inner;
                irqs_off_nested = arch::irqs_disabled();
                count_inner = Thread::Current::preemption_state().preemption_disabled_count();
            }
            irqs_off_after_inner = arch::irqs_disabled();
            count_after_inner = Thread::Current::preemption_state().preemption_disabled_count();
        }
        auto const count_after = Thread::Current::preemption_state().preemption_disabled_count();

        EXPECT_TRUE(!irqs_off_inside && !irqs_off_nested && !irqs_off_after_inner,
                    "RcuReadGuard leaves hardware interrupts enabled in thread context");
        EXPECT_TRUE(!arch::irqs_disabled(), "interrupts stay enabled after guard exit");
        EXPECT_TRUE(count_outer == count_before + 1 && count_inner == count_before + 2 &&
                        count_after_inner == count_before + 1 && count_after == count_before,
                    "nested guards track preemption disable count accurately");

        auto kept_off = false;
        {
            arch::AutoInterruptDisabler const off;
            {
                RcuReadGuard const guard;
                kept_off = arch::irqs_disabled();
            }
            kept_off &= arch::irqs_disabled();
        }
        EXPECT_TRUE(kept_off && !arch::irqs_disabled(),
                    "a guard taken with interrupts already off leaves them off");

        // Regression check for the inverted teardown order bug: raising a local
        // reschedule request inside RcuReadGuard must be consumed on exit rather
        // than dropped while interrupts are masked.
        auto pending_inside = false;
        {
            RcuReadGuard const guard;
            task::RescheduleRequest::raise();
            pending_inside = task::RescheduleRequest::is_raised();
        }
        EXPECT_TRUE(pending_inside, "reschedule stays pending while inside RcuReadGuard");
        EXPECT_TRUE(!task::RescheduleRequest::is_raised(),
                    "pending local reschedule is delivered when RcuReadGuard exits");
    }

    auto check_idle() -> void {
        auto const first = time::SteadyClock::now();
        sync::rcu_synchronize();
        auto const first_took = elapsed_since(first);
        auto const second = time::SteadyClock::now();
        sync::rcu_synchronize();
        auto const second_took = elapsed_since(second);
        log::info("rcu: no reader: {} us, then {} us", first_took.count() / 1000,
                  second_took.count() / 1000);
        EXPECT_TRUE(first_took < Duration(PROMPT) && second_took < Duration(PROMPT),
                    "synchronize() with no reader returns promptly, twice");
    }

    struct Barrier {
        std::atomic<bool> in_section{false};
        std::atomic<bool> irqs_enabled_in_section{false};
        std::atomic<bool> entered{false};
        TimePoint<> entered_at;
        std::atomic<bool> held_long_enough{false};
        std::atomic<bool> returned{false};
        std::atomic<bool> returned_in_section{false};
    };
    Barrier BARRIER;

    auto barrier_reader(void *) -> i32 {
        RcuReadGuard const guard;
        BARRIER.irqs_enabled_in_section.store(!arch::irqs_disabled(), std::memory_order_relaxed);
        BARRIER.in_section.store(true, std::memory_order_release);
        auto const give_up = time::SteadyClock::now() + GIVE_UP;
        for (;;) {
            auto const now = time::SteadyClock::now();
            if (BARRIER.entered.load(std::memory_order_acquire) &&
                now >= BARRIER.entered_at + HOLD) {
                BARRIER.held_long_enough.store(true, std::memory_order_relaxed);
                break;
            }
            if (now > give_up) {
                break;
            }
            arch::spin_hint();
        }
        BARRIER.returned_in_section.store(BARRIER.returned.load(std::memory_order_acquire),
                                          std::memory_order_relaxed);
        return 0;
    }

    auto barrier_writer(void *) -> i32 {
        BARRIER.entered_at = time::SteadyClock::now();
        BARRIER.entered.store(true, std::memory_order_release);
        sync::rcu_synchronize();
        BARRIER.returned.store(true, std::memory_order_release);
        return 0;
    }

    auto wait_for_flag(std::atomic<bool> const &flag) -> bool {
        auto const give_up = time::SteadyClock::now() + LOST_AFTER;
        while (!flag.load(std::memory_order_acquire)) {
            if (time::SteadyClock::now() > give_up) {
                return false;
            }
            auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        }
        return true;
    }

    auto check_barrier(CpuNum const reader_cpu, CpuNum const writer_cpu) -> bool {
        log::info("rcu: barrier, reader on CPU {}, writer on CPU {}", reader_cpu, writer_cpu);
        BARRIER.in_section.store(false, std::memory_order_relaxed);
        BARRIER.irqs_enabled_in_section.store(false, std::memory_order_relaxed);
        BARRIER.entered.store(false, std::memory_order_relaxed);
        BARRIER.held_long_enough.store(false, std::memory_order_relaxed);
        BARRIER.returned.store(false, std::memory_order_relaxed);
        BARRIER.returned_in_section.store(false, std::memory_order_relaxed);

        auto *const reader = spawn_pinned("rcu.test/reader", barrier_reader, nullptr, reader_cpu);
        auto const reading = wait_for_flag(BARRIER.in_section);
        auto *const writer = spawn_pinned("rcu.test/writer", barrier_writer, nullptr, writer_cpu);
        auto const joined_reader = join_within(reader);
        auto const joined_writer = join_within(writer);

        EXPECT_TRUE(reading && joined_reader && joined_writer,
                    "the reader is in its section and both threads end");
        EXPECT_TRUE(BARRIER.irqs_enabled_in_section.load(std::memory_order_relaxed),
                    "reader held RCU barrier with hardware interrupts enabled");
        EXPECT_TRUE(BARRIER.held_long_enough.load(std::memory_order_relaxed),
                    "the reader held its section for as long as the writer had been in the call");
        EXPECT_TRUE(!BARRIER.returned_in_section.load(std::memory_order_relaxed),
                    "synchronize() had not returned while the reader's section was open");
        EXPECT_TRUE(BARRIER.returned.load(std::memory_order_acquire),
                    "and it returns once the reader has left");
        return reading && joined_reader && joined_writer &&
               BARRIER.held_long_enough.load(std::memory_order_relaxed);
    }

    // Multi-writer coalescing: 4 writers retract their own pointers while a
    // reader on another CPU holds its guard, and all 4 call rcu_synchronize()
    // concurrently. None may return before the reader leaves, and all must
    // complete promptly once it does.
    constexpr usize NUM_COALESCE_WRITERS = 4;
    struct Coalesce {
        RcuPointer<Probe> pointers[NUM_COALESCE_WRITERS];
        Probe probes[NUM_COALESCE_WRITERS];
        std::atomic<bool> reader_ready{false};
        std::atomic<bool> release_reader{false};
        std::atomic<u32> writers_started{0};
        std::atomic<u32> premature_returns{0};
        std::atomic<u32> dead_seen{0};
        std::atomic<bool> reader_still_in{false};
    };
    Coalesce COALESCE;
    usize COALESCE_IDS[NUM_COALESCE_WRITERS];

    auto coalesce_reader(void *) -> i32 {
        RcuReadGuard const guard;
        Probe *held[NUM_COALESCE_WRITERS]{};
        for (usize i = 0; i < NUM_COALESCE_WRITERS; ++i) {
            held[i] = COALESCE.pointers[i].read(guard);
        }
        COALESCE.reader_still_in.store(true, std::memory_order_release);
        COALESCE.reader_ready.store(true, std::memory_order_release);

        auto const give_up = time::SteadyClock::now() + GIVE_UP;
        while (!COALESCE.release_reader.load(std::memory_order_acquire)) {
            if (time::SteadyClock::now() > give_up) {
                break;
            }
            arch::spin_hint();
        }
        for (usize i = 0; i < NUM_COALESCE_WRITERS; ++i) {
            if (held[i] != nullptr && !held[i]->alive.load(std::memory_order_acquire)) {
                COALESCE.dead_seen.fetch_add(1, std::memory_order_relaxed);
            }
        }
        COALESCE.reader_still_in.store(false, std::memory_order_release);
        return 0;
    }

    auto coalesce_writer(void *const arg) -> i32 {
        auto const id = *static_cast<usize *>(arg);
        auto *const gone = COALESCE.pointers[id].retract();
        COALESCE.writers_started.fetch_add(1, std::memory_order_release);
        sync::rcu_synchronize();
        if (COALESCE.reader_still_in.load(std::memory_order_acquire)) {
            COALESCE.premature_returns.fetch_add(1, std::memory_order_relaxed);
        }
        if (gone != nullptr) {
            gone->alive.store(false, std::memory_order_release);
        }
        return 0;
    }

    auto check_coalescing(CpuNum const reader_cpu, CpuNum const writer_cpu) -> bool {
        COALESCE.reader_ready.store(false, std::memory_order_relaxed);
        COALESCE.release_reader.store(false, std::memory_order_relaxed);
        COALESCE.writers_started.store(0, std::memory_order_relaxed);
        COALESCE.premature_returns.store(0, std::memory_order_relaxed);
        COALESCE.dead_seen.store(0, std::memory_order_relaxed);
        COALESCE.reader_still_in.store(false, std::memory_order_relaxed);

        for (usize i = 0; i < NUM_COALESCE_WRITERS; ++i) {
            COALESCE_IDS[i] = i;
            COALESCE.probes[i].alive.store(true, std::memory_order_release);
            auto const _ = COALESCE.pointers[i].retract();
            COALESCE.pointers[i].publish(&COALESCE.probes[i]);
        }

        auto *const reader = spawn_pinned("rcu.test/coal_r", coalesce_reader, nullptr, reader_cpu);
        auto const ready = wait_for_flag(COALESCE.reader_ready);

        Thread *writers[NUM_COALESCE_WRITERS]{};
        for (usize i = 0; i < NUM_COALESCE_WRITERS; ++i) {
            writers[i] =
                spawn_pinned("rcu.test/coal_w", coalesce_writer, &COALESCE_IDS[i], writer_cpu);
        }

        auto const wait_start = time::SteadyClock::now();
        while (COALESCE.writers_started.load(std::memory_order_acquire) < NUM_COALESCE_WRITERS &&
               elapsed_since(wait_start) < LOST_AFTER) {
            auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        }
        // Let all four writers settle into RcuCoordinator before releasing the reader.
        auto _ = Thread::Current::sleep_for(Milliseconds(20), task::Interruptible::No);
        COALESCE.release_reader.store(true, std::memory_order_release);

        auto joined = join_within(reader);
        for (usize i = 0; i < NUM_COALESCE_WRITERS; ++i) {
            joined &= join_within(writers[i]);
        }

        EXPECT_TRUE(ready && joined, "coalescing reader and all 4 writers complete without hang");
        EXPECT_EQ(COALESCE.premature_returns.load(std::memory_order_relaxed), u32{0},
                  "no coalesced writer returned while the reader held its guard");
        EXPECT_EQ(COALESCE.dead_seen.load(std::memory_order_relaxed), u32{0},
                  "reader observed zero freed objects across coalesced writers");
        return ready && joined;
    }

    struct Stress {
        RcuPointer<Probe> pointer;
        Probe probes[STRESS_ROUNDS];
        std::atomic<bool> stop{false};
        std::atomic<u64> seen[MAX_CPU]{};
        std::atomic<u64> dead[MAX_CPU]{};
    };
    Stress STRESS;
    CpuNum STRESS_CPUS[MAX_CPU];

    auto look_once(CpuNum const cpu) -> bool {
        RcuReadGuard const guard;
        auto *const probe = STRESS.pointer.read(guard);
        if (probe == nullptr) {
            return false;
        }
        STRESS.seen[cpu].fetch_add(1, std::memory_order_relaxed);
        for (usize i = 0; i < LOOK_FOR; ++i) {
            if (!probe->alive.load(std::memory_order_acquire)) {
                STRESS.dead[cpu].fetch_add(1, std::memory_order_relaxed);
                break;
            }
            arch::spin_hint();
        }
        return true;
    }

    auto stress_reader(void *const arg) -> i32 {
        auto const cpu = *static_cast<CpuNum *>(arg);
        while (!STRESS.stop.load(std::memory_order_acquire)) {
            if (!look_once(cpu)) {
                for (usize i = 0; i < 64; ++i) {
                    arch::spin_hint();
                }
            }
        }
        return 0;
    }

    auto check_stress(CpuMask const &reader_cpus) -> bool {
        STRESS.stop.store(false, std::memory_order_relaxed);
        for (usize i = 0; i < MAX_CPU; ++i) {
            STRESS.seen[i].store(0, std::memory_order_relaxed);
            STRESS.dead[i].store(0, std::memory_order_relaxed);
        }
        for (auto &probe: STRESS.probes) {
            probe.alive.store(false, std::memory_order_relaxed);
        }

        Thread *readers[MAX_CPU]{};
        reader_cpus.for_each([&readers](CpuNum const cpu) {
            STRESS_CPUS[cpu] = cpu;
            readers[cpu] = spawn_pinned("rcu.test/look", stress_reader, &STRESS_CPUS[cpu], cpu);
        });

        for (usize round = 0; round < STRESS_ROUNDS; ++round) {
            auto &probe = STRESS.probes[round];
            probe.alive.store(true, std::memory_order_release);
            STRESS.pointer.publish(&probe);
            auto _ = Thread::Current::sleep_for(Microseconds(200), task::Interruptible::No);
            auto *const gone = STRESS.pointer.retract();
            sync::rcu_synchronize();
            gone->alive.store(false, std::memory_order_release);
        }
        STRESS.stop.store(true, std::memory_order_release);

        auto joined = true;
        auto every_reader_saw = true;
        auto seen = u64{0};
        auto dead = u64{0};
        reader_cpus.for_each([&](CpuNum const cpu) {
            joined &= join_within(readers[cpu]);
            auto const saw = STRESS.seen[cpu].load(std::memory_order_relaxed);
            every_reader_saw &= saw > 0;
            seen += saw;
            dead += STRESS.dead[cpu].load(std::memory_order_relaxed);
        });
        log::info("rcu: {} rounds, {} readers saw the object {} times, {} of them dead",
                  STRESS_ROUNDS, reader_cpus.count(), seen, dead);
        EXPECT_TRUE(joined, "the readers start and end");
        EXPECT_TRUE(
            every_reader_saw && seen >= STRESS_ROUNDS / 4,
            "every reader looked at the object, in at least a quarter of the rounds in all");
        EXPECT_EQ(dead, u64{0}, "and none found it dead");
        return joined;
    }

    auto check_offline(CpuNum const cpu, CpuNum const writer_cpu) -> void {
        auto const deadline = time::Deadline::at(time::SteadyClock::now() + LOST_AFTER);
        auto const taken = take_cpu_offline(cpu, deadline);
        if (taken == Status::NotSupported) {
            KTEST_SKIP("no CPU hotplug in this build, the offline case is skipped");
        }
        EXPECT_TRUE(taken == Status::Ok && !Cpu::online_mask().test(cpu), "a CPU is taken offline");
        if (taken != Status::Ok) {
            log::error("rcu:   take_cpu_offline answered {}", to_string(taken));
            return;
        }
        auto const start = time::SteadyClock::now();
        sync::rcu_synchronize();
        EXPECT_TRUE(elapsed_since(start) < Duration(PROMPT), "synchronize() returns with it away");
        auto const back = bring_cpu_online(cpu);
        EXPECT_TRUE(back == Status::Ok && Cpu::online_mask().test(cpu), "and the CPU comes back");
        if (back == Status::Ok) {
            check_barrier(cpu, writer_cpu);
        }
    }

    KTEST(Rcu, GuardPointerAndSynchronize) {
        check_pointer();
        check_guard();
        check_idle();

        auto const online = Cpu::online_mask();
        if (online.count() < 2) {
            KTEST_SKIP("one CPU only, the barrier, coalescing, stress and offline cases skipped");
        }
        auto writer_cpu = INVALID_CPU_NUM;
        online.for_each([&writer_cpu](CpuNum const cpu) {
            if (writer_cpu == INVALID_CPU_NUM) {
                writer_cpu = cpu;
            }
        });
        auto readers = online;
        readers.reset(writer_cpu);

        auto *const self = Thread::Current::get();
        self->set_cpu_affinity_hard(CpuMask::of(writer_cpu));
        auto _ = Thread::Current::sleep_for(Milliseconds(1), task::Interruptible::No);
        if (Cpu::id() != writer_cpu) {
            self->set_cpu_affinity_hard(cpu_possible_mask());
            FAIL("the test thread did not move to CPU {}", writer_cpu);
        }

        auto barriers_held = true;
        CpuNum first_reader_cpu = INVALID_CPU_NUM;
        readers.for_each([&](CpuNum const cpu) {
            if (first_reader_cpu == INVALID_CPU_NUM) {
                first_reader_cpu = cpu;
            }
            barriers_held &= check_barrier(cpu, writer_cpu);
        });
        auto const coalesced = check_coalescing(first_reader_cpu, writer_cpu);
        auto const stress_ended = check_stress(readers);

        auto target = INVALID_CPU_NUM;
        online.for_each([&target](CpuNum const cpu) {
            if (cpu != time::ClockSource::Default::cpunum()) {
                target = cpu;
            }
        });
        if (!barriers_held || !coalesced || !stress_ended) {
            EXPECT_TRUE(false, "a case above left a thread behind; the offline case is not run");
        } else if (target == INVALID_CPU_NUM || target == writer_cpu) {
            log::info("rcu: no CPU to take offline but the writer's and the clock owner's, "
                      "the offline case is skipped");
        } else {
            check_offline(target, writer_cpu);
        }
        self->set_cpu_affinity_hard(cpu_possible_mask());
    }
} // namespace
} // namespace ours
