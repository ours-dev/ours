/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// The checker (sched_checker/checker.hpp). One timer, on the CPU that turned it on, alternates
// between two events:
//
//  1. A look, one PERIOD after the last judgement: each active CPU with nothing runnable is paired
//     with a CPU holding a thread it may run, preferably one it would take from, and both CPUs'
//     thread counts are watched.
//  2. A judgement, WINDOW after a look that found a pair: the watches end, and each pair gets its
//     verdict from what they logged and from whether a thread still waits.
//
// Locks: m_switch serialises turn_on() and turn_off(), so that the timer is not armed while it is
// being cancelled. m_lock, a spin lock taken with interrupts off, covers the rest and is what the
// timer's handler takes. Order: m_switch, m_lock, then one run queue lock or the timer queue's at a
// time. The schedulers write the logs under their own locks and take none of these.
//
// A look runs in the timer interrupt and is bounded: at most one pass over the CPUs for each CPU,
// each asking for MAX_SCAN threads at most.
#include <ours/chrono.hpp>
#include <ours/lockdep.hpp>
#include <ours/sync/mutex.hpp>
#include <ours/sync/spin_lock.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/task/steal_policy.hpp>
#include <ours/time/clock.hpp>
#include <ours/time/timer.hpp>

#include <array>
#include <utility>

#include <sched_checker/checker.hpp>
#include <sched_domain/sched_domain.hpp>
#include <ustl/collections/static_vec.hpp>

namespace sched_checker {
using ours::CpuMask;
using ours::CpuNum;
using ours::MAX_CPU;
using ours::task::CountLog;
using ours::task::Scheduler;
using ours::task::StealPolicy;

namespace {
    constexpr auto PERIOD = ours::Seconds(1);
    constexpr auto WINDOW = ours::Milliseconds(100);

    /// The fewest threads |victim| must hold for |idle| to take from it: the threshold of the
    /// innermost domain that spans both.
    auto min_runnable_between(CpuNum const idle, CpuNum const victim) -> usize {
        auto const *domain = Scheduler::of(idle).sched_domain();
        while (domain != nullptr && !domain->span().test(victim)) {
            domain = domain->parent();
        }
        DEBUG_ASSERT(domain != nullptr, "No domain of CPU[{}] spans CPU[{}]", idle, victim);
        return StealPolicy::min_runnable(*domain);
    }

    /// The CPU to watch beside the idle |idle|: one with a thread it may run, the first it would
    /// take from if there is one.
    auto find_victim(CpuNum const idle, CpuMask const &active) -> ustl::Option<CpuNum> {
        ustl::Option<CpuNum> below_threshold;
        for (CpuNum cpu = 0; cpu < MAX_CPU; ++cpu) {
            if (cpu == idle || !active.test(cpu) ||
                Scheduler::of(cpu).num_runnable() < COUNT_WITH_A_WAITER) {
                continue;
            }
            auto const waiter = Scheduler::of(cpu).waiter_for(idle);
            if (!waiter) {
                continue;
            }
            if (waiter->num_runnable >= min_runnable_between(idle, cpu)) {
                return cpu;
            }
            if (!below_threshold) {
                below_threshold = ustl::Option<CpuNum>{cpu};
            }
        }
        return below_threshold;
    }

    class Checker {
      public:
        auto turn_on() -> void {
            ours::Guard<ours::sync::Mutex> serial{m_switch};
            ours::Guard<ours::sync::SpinLock, ours::IrqSave> guard{m_lock};
            if (m_state != State::Off) {
                return;
            }
            m_state = State::Waiting;
            arm(PERIOD);
        }

        auto turn_off() -> void {
            ours::Guard<ours::sync::Mutex> serial{m_switch};
            {
                ours::Guard<ours::sync::SpinLock, ours::IrqSave> guard{m_lock};
                if (m_state == State::Off) {
                    return;
                }
                // A handler that takes the lock from here on does nothing and arms nothing.
                m_state = State::Off;
            }
            // Without m_lock: a handler already running waits for it, and cancel() for the handler.
            auto _ = m_timer.cancel();

            ours::Guard<ours::sync::SpinLock, ours::IrqSave> guard{m_lock};
            m_counters.abandoned += m_suspects.size();
            m_suspects.clear();
            end_watches();
        }

        auto status() -> Status {
            ours::Guard<ours::sync::SpinLock, ours::IrqSave> guard{m_lock};
            return Status{.state = m_state, .counters = m_counters, .last = m_last};
        }

      private:
        struct Suspect {
            CpuNum idle;
            CpuNum victim;
        };

        TA_REQUIRES(m_lock)
        auto arm(ours::Duration const after) -> void {
            auto const deadline = ours::time::Deadline::at(ours::time::SteadyClock::now() + after);
            m_timer.activate(deadline, [this](ours::time::Timer *) { return on_timer(); });
        }

        auto on_timer() -> ours::time::Timer::HandlerResult {
            ours::Guard<ours::sync::SpinLock, ours::IrqSave> guard{m_lock};
            switch (m_state) {
                case State::Off:
                    // turn_off() came while this handler was on its way.
                    break;
                case State::Waiting:
                    look();
                    if (m_suspects.empty()) {
                        arm(PERIOD);
                    } else {
                        m_state = State::Watching;
                        arm(WINDOW);
                    }
                    break;
                case State::Watching:
                    judge();
                    m_state = State::Waiting;
                    arm(PERIOD);
                    break;
            }
            return ours::time::Timer::HandlerResult::Handled;
        }

        TA_REQUIRES(m_lock)
        auto look() -> void {
            m_counters.looks += 1;
            auto const active = Scheduler::peek_active_mask();
            for (CpuNum idle = 0; idle < MAX_CPU; ++idle) {
                if (!active.test(idle) || Scheduler::of(idle).num_runnable() != 0) {
                    continue;
                }
                auto const victim = find_victim(idle, active);
                if (victim && watch(idle) && watch(*victim)) {
                    // One suspect per idle CPU, so there is room.
                    auto _ = m_suspects.push_back(Suspect{idle, *victim});
                    m_counters.suspects += 1;
                }
            }
            // A CPU watched for a pair that could not be completed.
            if (m_suspects.empty()) {
                end_watches();
            }
        }

        TA_REQUIRES(m_lock)
        auto judge() -> void {
            // Before any log is read: a log is its scheduler's to write until the watch ends.
            end_watches();
            auto const active = Scheduler::peek_active_mask();
            for (auto const &suspect: m_suspects) {
                auto const waiter = Scheduler::of(suspect.victim).waiter_for(suspect.idle);
                auto const verdict =
                    Evidence{
                        .idle = m_logs[suspect.idle],
                        .victim = m_logs[suspect.victim],
                        .both_active = active.test(suspect.idle) && active.test(suspect.victim),
                        .still_waiting = waiter.is_some(),
                        .stealing = StealPolicy::enabled(),
                        .min_runnable = min_runnable_between(suspect.idle, suspect.victim),
                    }
                        .verdict();
                switch (verdict) {
                    case Verdict::Dismissed:
                        m_counters.dismissed += 1;
                        continue;
                    case Verdict::Missed:
                        m_counters.missed += 1;
                        break;
                    case Verdict::AllowedByPolicy:
                        m_counters.allowed_by_policy += 1;
                        break;
                }
                // Not dismissed, so a thread waits.
                m_last = ustl::Option<Finding>{Finding{
                    .idle = suspect.idle,
                    .victim = suspect.victim,
                    .verdict = verdict,
                    .num_runnable = waiter->num_runnable,
                    .waiter = waiter->name,
                    .idle_log = m_logs[suspect.idle],
                    .victim_log = m_logs[suspect.victim],
                }};
            }
            m_suspects.clear();
        }

        /// Whether |cpu| is watched into its log: once for all the suspects that name it. False
        /// when something else watches it.
        TA_REQUIRES(m_lock)
        auto watch(CpuNum const cpu) -> bool {
            if (m_watched.test(cpu)) {
                return true;
            }
            auto watch = Scheduler::of(cpu).watch_count(m_logs[cpu]);
            if (!watch) {
                return false;
            }
            // One watch per CPU, so there is room.
            auto _ = m_watches.push_back(std::move(*watch));
            m_watched.set(cpu);
            return true;
        }

        TA_REQUIRES(m_lock)
        auto end_watches() -> void {
            m_watches.clear();
            m_watched = CpuMask{};
        }

        ours::Lock<ours::sync::Mutex> m_switch{ours::lock_class<struct SchedCheckerSwitchLock>()};
        ours::Lock<ours::sync::SpinLock> m_lock{ours::lock_class<struct SchedCheckerLock>()};
        /// Armed under m_lock, cancelled without it.
        ours::time::Timer m_timer{};
        State m_state TA_GUARDED(m_lock) = State::Off;
        Counters m_counters TA_GUARDED(m_lock){};
        ustl::Option<Finding> m_last TA_GUARDED(m_lock){};
        ustl::collections::StaticVec<Suspect, MAX_CPU> m_suspects TA_GUARDED(m_lock){};
        /// By CPU. A scheduler writes its CPU's while the watch lasts, so m_lock does not cover it.
        std::array<CountLog, MAX_CPU> m_logs{};
        /// Declared after the logs, so that each watch ends before its log goes.
        ustl::collections::StaticVec<Scheduler::CountWatch, MAX_CPU> m_watches TA_GUARDED(m_lock){};
        CpuMask m_watched TA_GUARDED(m_lock){};
    };

    Checker CHECKER;
} // namespace

auto turn_on() -> void {
    CHECKER.turn_on();
}

auto turn_off() -> void {
    CHECKER.turn_off();
}

auto status() -> Status {
    return CHECKER.status();
}
} // namespace sched_checker
