/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_KERNEL_TESTS_TURN_LOG_HPP
#define OURS_KERNEL_TESTS_TURN_LOG_HPP 1

#include <ours/chrono.hpp>
#include <ours/cpu.hpp>
#include <ours/task/scheduler_common.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>
#include <ours/types.hpp>

#include <array>
#include <atomic>
#include <concepts>
#include <utility>

#include "scheduler_test_access.hpp"
#include "timer_queue_test_access.hpp"
#include <arch/auto_interrupt_disabler.hpp>
#include <arch/spin_hint.hpp>
#include <ustl/option.hpp>

namespace ours::task {
/// The turns that threads which never stop take on one CPU, written down by these threads
/// themselves as they run.
///
/// It is for a test that asks how soon a CPU gives way. A machine may let a CPU stand still for
/// longer than a slice, and wake the thread that watches from another CPU as late as that. So a
/// turn is measured by the CPU time its thread had, in which a CPU that stands still has no part,
/// and is over when the next thread has written, whenever somebody comes to read it.
class TurnLog {
  public:
    struct Turn {
        Thread const *thread = nullptr;
        /// When the thread first wrote, and when the one before it last did. The CPU switched in
        /// between.
        TimePoint<> began{};
        TimePoint<> last_ended{};
        /// Whether the CPU went straight from the one to the other. If not, a thread that does not
        /// write ran in between, or one that would have, on a CPU that stood still all the time.
        bool is_direct = false;
        /// What the thread was owed, in its virtual time, as of a charge in between.
        SchedDuration lag{0};
        /// The thread at the head of the queue, and what that one was owed. Null for none.
        Thread const *waiting = nullptr;
        SchedDuration waiting_lag{0};
    };

    /// A moment in a turn.
    struct Mark {
        usize turn = 0;
        /// The CPU time the thread had had.
        Duration ran{0};
        TimePoint<> at{};
    };

    /// What the running thread did about a request to give the CPU up.
    enum class Response : u8 {
        GaveWay,
        WentOn,
        /// The machine stood still where that hides which of the two it was, or the request took
        /// too long to make.
        Unclear,
    };

    static auto name_of(Response const response) -> char const * {
        switch (response) {
            using enum Response;
            case GaveWay:
                return "gave way";
            case WentOn:
                return "went on";
            case Unclear:
                return "cannot be told";
        }
        return "?";
    }

    explicit TurnLog(CpuNum const cpu) : m_cpu(cpu) {}

    /// The threads of |cpu| call this over and over, and nobody else does.
    auto look() -> void {
        // The CPU picks no thread here, so one thread at a time writes.
        arch::AutoInterruptDisabler const no_interrupts;
        auto const now = time::SteadyClock::now();
        auto const last_look = std::exchange(m_last_look, now);
        auto const num_turns = m_num_turns.load(std::memory_order_relaxed);
        if (num_turns == CAPACITY) {
            return;
        }

        auto const num_switches = SchedulerTestAccess::num_switches(m_cpu);
        auto const switches = num_switches - std::exchange(m_num_switches, num_switches);
        if (switches != 0 || num_turns == 0) {
            if (num_turns > 0) {
                m_entries[num_turns - 1].was_cut_short = now < m_slice_ends;
            }
            write(m_entries[num_turns].turn, now, last_look, switches == 1);
            m_num_turns.store(num_turns + 1, std::memory_order_release);
        } else if (now - last_look <= STOOD_STILL) {
            m_entries[num_turns - 1].ran.fetch_add((now - last_look).count(),
                                                   std::memory_order_relaxed);
        }
        m_slice_ends = time::TimerQueueTestAccess::preemption_deadline(m_cpu);
    }

    /// Returns: how many turns have begun, of those that are written down.
    auto num_turns() const -> usize {
        return m_num_turns.load(std::memory_order_acquire);
    }

    /// |index| is below num_turns().
    auto turn(usize const index) const -> Turn const & {
        return m_entries[index].turn;
    }

    /// Waits for a turn to start whose thread is owed what |is_wanted| asks for, and answers which
    /// it is. Nothing if none did within |limit|, or in all the log has room for.
    ///
    /// It spins, and so does spin_into(): a sleep ends with a timer, and the host of an emulated
    /// CPU may put that off for longer than a turn.
    template <typename Predicate>
        requires std::predicate<Predicate const &, SchedDuration>
    auto spin_until_a_start(Predicate const &is_wanted, Duration const limit) const
        -> ustl::Option<usize> {
        auto const deadline = time::SteadyClock::now() + limit;
        auto seen = num_turns();
        while (seen < CAPACITY && time::SteadyClock::now() < deadline) {
            auto const now = num_turns();
            if (now != std::exchange(seen, now) && turn(now - 1).is_direct &&
                is_wanted(turn(now - 1).lag)) {
                return now - 1;
            }
            arch::spin_hint();
        }
        return ustl::NONE;
    }

    /// Waits until the turn |index| has lasted for |into|. False if it was over before.
    auto spin_into(usize const index, Duration const into) const -> bool {
        auto const until = turn(index).began + into;
        while (time::SteadyClock::now() < until) {
            arch::spin_hint();
        }
        return num_turns() == index + 1;
    }

    /// The present moment. A turn must have begun.
    auto mark() const -> Mark {
        auto const turn = num_turns() - 1;
        return {.turn = turn, .ran = ran(turn), .at = time::SteadyClock::now()};
    }

    /// CPU time that the thread whose turn it was is owed at least at |mark|, negative if it owes.
    /// For two threads of the default weight, of which one waits: half of what the other has run is
    /// over its share. What the one that waits owes is the same.
    auto owed_at(Mark const &mark) const -> SchedDuration {
        auto const &turn = this->turn(mark.turn);
        return to_real_time(turn.lag, priority_to_weight(DEFAULT_PRIORITY)) -
               to_sched_duration(mark.at - turn.last_ended) / 2;
    }

    /// What the thread that ran at |before| did about a request that was made between |before| and
    /// |after|: whether it had less than |limit| of the CPU from |before| on, or as much as |limit|
    /// from |after| on. Nothing while neither is known.
    ///
    /// A turn that was over only once its slice was does not answer the request, nor does one that
    /// another thread's wakeup ended.
    auto response(Mark const &before, Mark const &after, Duration const limit) const
        -> ustl::Option<Response> {
        // Read first: what a turn that is over ran for does not change any more.
        auto const is_over = num_turns() > before.turn + 1;
        auto const ran = this->ran(before.turn);
        if (after.turn == before.turn && ran - after.ran >= limit) {
            return Response::WentOn;
        }
        if (!is_over) {
            return ustl::NONE;
        }
        if (m_entries[before.turn].was_cut_short && turn(before.turn + 1).is_direct &&
            ran - before.ran < limit) {
            return Response::GaveWay;
        }
        return Response::Unclear;
    }

  private:
    /// Many times what a trial waits for.
    static constexpr usize CAPACITY = 128;

    /// A thread that runs looks again far sooner than this, an interrupt in between included.
    static constexpr auto STOOD_STILL = Microseconds(200);

    /// |turn| is written before the entry is counted in |m_num_turns|, |was_cut_short| before the
    /// next one is.
    struct Entry {
        Turn turn;
        std::atomic<Duration::rep> ran{0};
        bool was_cut_short = false;
    };

    auto ran(usize const index) const -> Duration {
        return Duration(m_entries[index].ran.load(std::memory_order_relaxed));
    }

    auto write(Turn &turn, TimePoint<> const now, TimePoint<> const last_look,
               bool const is_direct) const -> void {
        auto const requests = SchedulerTestAccess::waiting_requests(m_cpu);
        turn = {.thread = Thread::Current::get(),
                .began = now,
                .last_ended = last_look,
                .is_direct = is_direct,
                .lag = SchedulerTestAccess::running(m_cpu).lag};
        if (requests.count > 0) {
            turn.waiting = requests.entries[0].thread;
            turn.waiting_lag = requests.entries[0].lag;
        }
    }

    CpuNum const m_cpu;
    std::array<Entry, CAPACITY> m_entries{};
    std::atomic<usize> m_num_turns{0};

    /// The writers' own.
    TimePoint<> m_last_look{};
    usize m_num_switches = 0;
    /// The CPU's preemption deadline as of the last look.
    TimePoint<> m_slice_ends{};
};
} // namespace ours::task

#endif // #ifndef OURS_KERNEL_TESTS_TURN_LOG_HPP
