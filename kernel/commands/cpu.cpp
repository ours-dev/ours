/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// `cpu`: takes a CPU offline or back online and reports where each CPU stands.
//
//   cpu status          what runs the kernel (bare metal, hypervisor, emulator), then each CPU's
//                       online and active state and its idle thread's state
//   cpu offline <cpu>   take_cpu_offline()
//   cpu online <cpu>    bring_cpu_online()
#include <ours/cpu.hpp>
#include <ours/cpu_hotplug.hpp>
#include <ours/cpu_mask.hpp>
#include <ours/task/idle_power_thread.hpp>
#include <ours/task/scheduler.hpp>
#include <ours/time/clock.hpp>

#include <string_view>

#include <arch/machine.hpp>
#include <gktl/command.hpp>
#include <gktl/options.hpp>
#include <gktl/report.hpp>
#include <logz4/log.hpp>
#include <ustl/option.hpp>

namespace ours {
namespace {
    /// How long a Dpc worker of the CPU going offline may take to finish the callback it is in.
    constexpr auto STOP_WORKERS_WITHIN = Seconds(5);

    auto to_string(task::IdlePowerThread::State const state) -> char const * {
        switch (state) {
            case task::IdlePowerThread::State::Booting:
                return "booting";
            case task::IdlePowerThread::State::Running:
                return "running";
            case task::IdlePowerThread::State::Leaving:
                return "leaving";
            case task::IdlePowerThread::State::Offline:
                return "offline";
            case task::IdlePowerThread::State::Suspend:
                return "suspend";
        }
        return "?";
    }

    auto status() -> int {
        log::info("machine: {}", arch::to_string(arch::machine_kind()));
        auto const active = task::Scheduler::peek_active_mask();
        cpu_possible_mask().for_each([&active](CpuNum const cpu) {
            log::info("cpu {}: {}, {}, idle thread {}", cpu,
                      Cpu::is_online(cpu) ? "online" : "not online",
                      active.test(cpu) ? "active" : "inactive",
                      to_string(task::IdlePowerThread::Current::get(cpu).state()));
        });
        return 0;
    }

    auto cpu_command(gktl::Invocation const &invocation) -> int {
        constexpr std::string_view VERBS[] = {"status", "offline", "online"};
        auto options = gktl::Options{"cpu"};
        options.add<std::string_view>("verb").required().choices(VERBS).help(
            "status lists the CPUs, offline and online move one");
        options.add<u64>("cpu").help("the CPU to take offline or bring online");

        auto const parsed = options.parse(invocation);
        if (parsed.is_err()) {
            gktl::reject(options, parsed.unwrap_err());
            return 1;
        }
        auto const values = parsed.unwrap();
        auto const which = values.get<std::string_view>("verb");
        if (which == "status") {
            if (values.has("cpu")) {
                log::error("cpu: verb=status takes no cpu");
                gktl::print_usage(options);
                return 1;
            }
            return status();
        }
        if (!values.has("cpu")) {
            log::error("cpu: verb={} needs cpu=<number>", which);
            gktl::print_usage(options);
            return 1;
        }
        auto const cpu = static_cast<CpuNum>(values.get<u64>("cpu"));
        auto const result =
            which == "offline" ? take_cpu_offline(cpu, time::Deadline::at(time::SteadyClock::now() +
                                                                          STOP_WORKERS_WITHIN))
                               : bring_cpu_online(cpu);
        if (result != Status::Ok) {
            log::warn("cpu {} {}: {}", which, cpu, to_string(result));
            return 1;
        }
        log::info("cpu {} {}: ok", which, cpu);
        return 0;
    }
} // namespace
} // namespace ours

GKTL_COMMAND(Cpu, "cpu", ours::cpu_command,
             "cpu verb=<status|offline|online> [cpu=<N>]: list the CPUs, or take one offline "
             "and bring it back");
