/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include "shell_jobs.hpp"

#include <ours/object_info.hpp>
#include <ours/port.hpp>
#include <ours/signals.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <utility>

#include <ort/debug.hpp>

namespace shell {
using ours::Instant;
using ours::Signals;
using ours::Status;
using ours::Uandle;

namespace {
    /// "[<number>] <state> <command>" on a line of its own, and |rest| after it.
    auto say(usize const number, std::string_view const state, std::string_view const command,
             std::string_view const rest) -> void {
        auto _ =
            ort::debug_line({"[", app::format_u64(number).view(), "] ", state, " ", command, rest});
    }
} // namespace

auto Command::parse(std::span<std::string_view> const words) -> ustl::Option<Command> {
    auto args = words;
    auto const in_background = !words.empty() && words.back().ends_with('&');
    if (in_background) {
        words.back().remove_suffix(1);
        if (words.back().empty()) {
            args = words.first(words.size() - 1);
        }
        if (args.empty()) {
            return ustl::NONE;
        }
    }
    if (std::ranges::any_of(args,
                            [](std::string_view const word) { return word.ends_with('&'); })) {
        return ustl::NONE;
    }
    return ustl::some(Command{.args = args, .in_background = in_background});
}

auto exit_code_of(Uandle const process) -> ustl::Result<i64, Status> {
    auto info = ours::InfoProcess{};
    if (auto const status = ours::object_get_info(process, ours::InfoTopic::Process, &info,
                                                  sizeof(info), nullptr, nullptr);
        status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(info.return_code);
}

JobTable::~JobTable() {
    for (auto const &job: m_jobs) {
        if (job.is_some()) {
            auto _ = ours::uandle_close(job->process);
        }
    }
    if (m_port != Uandle::Invalid) {
        auto _ = ours::uandle_close(m_port);
    }
}

auto JobTable::make_room() -> bool {
    auto const has_room = [&] {
        return std::ranges::any_of(m_jobs, [](auto const &job) { return job.is_none(); });
    };
    if (!has_room()) {
        report_ended();
    }
    return has_room();
}

auto JobTable::add(Uandle const process, std::span<std::string_view const> const args)
    -> ustl::Result<usize, Status> {
    auto const place = std::ranges::find_if(m_jobs, [](auto const &job) { return job.is_none(); });
    auto const number = static_cast<usize>(place - m_jobs.begin()) + 1;
    auto const watch = [&] {
        if (m_port == Uandle::Invalid) {
            if (auto const status = ours::port_create(ours::PortCreateOptions::None, &m_port);
                status != Status::Ok) {
                return status;
            }
        }
        return ours::object_wait_async(process, m_port, number, Signals::Terminated,
                                       ours::WaitAsyncOptions::None);
    };
    if (auto const status = watch(); status != Status::Ok) {
        auto _ = ours::uandle_close(process);
        return ustl::err(status);
    }
    auto job = Job{.process = process, .command = {}};
    for (auto const &arg: args) {
        if (&arg != args.data()) {
            job.command.append(" ");
        }
        job.command.append(arg);
    }
    *place = ustl::some(job);
    return ustl::ok(number);
}

auto JobTable::next_ended(Instant const deadline) -> ustl::Result<Ended, Status> {
    if (std::ranges::all_of(m_jobs, [](auto const &job) { return job.is_none(); })) {
        return ustl::err(Status::NotFound);
    }
    auto packet = ours::PortPacket{};
    if (auto const status = ours::port_wait(m_port, deadline, &packet); status != Status::Ok) {
        return ustl::err(status);
    }
    auto &place = m_jobs[packet.key - 1];
    auto const ended = Ended{
        .number = packet.key, .command = place->command, .exit_code = exit_code_of(place->process)};
    auto _ = ours::uandle_close(place->process);
    place = ustl::NONE;
    return ustl::ok(ended);
}

auto JobTable::report_ended() -> void {
    while (report_next(0)) {
    }
}

auto JobTable::show_running() const -> void {
    for (auto number = usize{1}; number <= MAX_JOBS; ++number) {
        if (has(number)) {
            say(number, "running", m_jobs[number - 1]->command.view(), "");
        }
    }
}

auto JobTable::wait_for(usize const number) -> void {
    if (!has(number)) {
        auto _ = ort::debug_line({"shell: no job ", app::format_u64(number).view()});
        return;
    }
    while (has(number) && report_next(ours::INSTANT_INFINITE)) {
    }
}

auto JobTable::wait_for_all() -> void {
    while (report_next(ours::INSTANT_INFINITE)) {
    }
}

auto JobTable::has(usize const number) const -> bool {
    return number >= 1 && number <= MAX_JOBS && m_jobs[number - 1].is_some();
}

auto JobTable::report_next(Instant const deadline) -> bool {
    auto const ended = next_ended(deadline);
    if (ended.is_err()) {
        // Neither is a failure: no job is left, or none has ended yet.
        auto const why = ended.unwrap_err();
        if (why != Status::NotFound && why != Status::TimeOut) {
            auto _ = ort::debug_line({"shell: waiting for a job = ", ours::to_string(why)});
        }
        return false;
    }
    // " (exit=" and an i64 and ")", or " (exit unknown: " and a status's name and ")".
    auto how = app::Text<64>{};
    if (ended->exit_code.is_ok()) {
        char code[21];
        how.append(" (exit=");
        how.append(ort::signed_decimal(*ended->exit_code, code));
    } else {
        how.append(" (exit unknown: ");
        how.append(ours::to_string(ended->exit_code.unwrap_err()));
    }
    how.append(")");
    say(ended->number, "done", ended->command.view(), how.view());
    return true;
}
} // namespace shell
