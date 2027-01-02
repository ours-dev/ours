/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `schedcheck`: the scheduler's sanity checker (//kernel/lib/sched_checker), which reports a CPU
// that stays idle while a thread it may run waits on another. It is off at boot.
//
//   schedcheck on      starts it, with a look every second
//   schedcheck off     stops it
//   schedcheck status  whether it is on, what it has counted since boot, and its latest finding:
//                      the two CPUs, the thread that waited, and each CPU's thread count changes
//                      across the window, at the times the log lines are stamped with
#include <ours/cpu.hpp>

#include <string_view>

#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <logz4/log.hpp>
#include <sched_checker/checker.hpp>
#include <sched_checker/count_log.hpp>

namespace ours {
namespace {
    using sched_checker::State;
    using sched_checker::Verdict;

    auto name_of(State const state) -> char const * {
        switch (state) {
            case State::Off:
                return "off";
            case State::Waiting:
                return "on, waiting for the next look";
            case State::Watching:
                return "on, watching the suspects of a look";
        }
        return "?";
    }

    auto name_of(Verdict const verdict) -> char const * {
        switch (verdict) {
            case Verdict::Dismissed:
                return "dismissed";
            case Verdict::Missed:
                return "missed";
            case Verdict::AllowedByPolicy:
                return "allowed by policy";
        }
        return "?";
    }

    auto show_log(CpuNum const cpu, sched_checker::CountLog const &counts) -> void {
        log::info("schedcheck: cpu{} held from {} to {} threads, {} changes not kept", cpu,
                  counts.lowest(), counts.highest(), counts.num_dropped());
        for (auto const &entry: counts.entries()) {
            log::info("schedcheck: cpu{} at {}: {} threads", cpu,
                      entry.at.time_since_epoch().count(), entry.count);
        }
    }

    // Out of line: the status holds two logs, and the options fill much of their caller's frame.
    [[gnu::noinline]]
    auto show() -> void {
        auto const status = sched_checker::status();
        auto const &counters = status.counters;
        log::info("schedcheck: {}", name_of(status.state));
        log::info("schedcheck: {} looks, {} suspects: {} dismissed, {} missed, {} allowed by "
                  "policy, {} abandoned",
                  counters.looks, counters.suspects, counters.dismissed, counters.missed,
                  counters.allowed_by_policy, counters.abandoned);
        if (!status.last) {
            log::info("schedcheck: nothing found yet");
            return;
        }
        auto const &finding = *status.last;
        log::info("schedcheck: last finding, {}: cpu{} stayed idle while cpu{} held {} threads, "
                  "\"{}\" waiting",
                  name_of(finding.verdict), finding.idle, finding.victim, finding.num_runnable,
                  finding.waiter.data());
        show_log(finding.idle, finding.idle_log);
        show_log(finding.victim, finding.victim_log);
    }

    auto sched_checker_command(gktl::Invocation const &invocation) -> int {
        // A word alone reads as a boolean set, so each verb is an option of its own.
        auto options = gktl::Options{"schedcheck"};
        options.add<bool>("on").help("start checking");
        options.add<bool>("off").help("stop checking");
        options.add<bool>("status").help("print what the checker has counted and found");
        auto const parsed = options.parse(invocation);
        if (parsed.is_err()) {
            gktl::reject(options, parsed.unwrap_err());
            return 1;
        }
        auto const values = parsed.unwrap();
        auto const asks = [&values](std::string_view const verb) {
            return values.has(verb) && values.get<bool>(verb);
        };
        if (int{asks("on")} + int{asks("off")} + int{asks("status")} != 1) {
            log::error("schedcheck: takes one of on, off and status");
            gktl::print_usage(options);
            return 1;
        }

        if (asks("status")) {
            show();
            return 0;
        }
        if (asks("on")) {
            sched_checker::turn_on();
        } else {
            sched_checker::turn_off();
        }
        log::info("schedcheck: {}", asks("on") ? "on" : "off");
        return 0;
    }
} // namespace
} // namespace ours

GKTL_COMMAND(SchedCheck, "schedcheck", ours::sched_checker_command,
             "schedcheck <on|off|status>: report a CPU that stays idle while a thread waits on "
             "another");
