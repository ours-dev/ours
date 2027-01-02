/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// A minimal serial-interactive shell over the gktl command registry: a bring-up console that reads
// lines through the unified platform debug console driver (interrupt-driven RX) and dispatches
// commands, which is also how the sampling profiler and ktest are driven in automated runs.
#include <ours/boot/options.hpp>
#include <ours/platform/debug_console.hpp>
#include <ours/task/thread.hpp>

#include <gktl/command.hpp>
#include <gktl/init_hook.hpp>
#include <kshell/command_words.hpp>
#include <kshell/line_buffer.hpp>
#include <logz4/domain.hpp>
#include <logz4/log.hpp>

namespace kshell {
namespace {
    auto console_write(char const *const s, usize const n) -> void {
        ours::platform::debug_console_write(s, n);
    }

    auto dispatch(char *line) -> void {
        auto words = CommandWords::split(line);
        if (words.is_none()) {
            // Error level: a script reading this console fails on it.
            logz4::LogDomain<"kshell"> domain;
            log::error("nothing ran: a command takes at most {} arguments", gktl::MAX_OPTIONS);
            return;
        }
        auto const argc = static_cast<int>(words.value().count());
        auto *const argv = words.value().argv();
        if (argc != 0) {
            // The shell's own line, in the shell's domain. The scope closes before the command
            // runs: a LogDomain reaches every callee, and `prof: stopped` is prof talking, not
            // kshell, nor should `log level kshell warn` silence it.
            {
                logz4::LogDomain<"kshell"> domain;
                log::debug("run '{}' with {} argument(s)", argv[0], argc - 1);
            }
            if (!gktl::run_command(argc, argv)) {
                // Error level: a script reading this console fails on it.
                logz4::LogDomain<"kshell"> domain;
                log::error("nothing ran: no command is named '{}'", argv[0]);
            }
        }
    }

    auto end_line(LineBuffer &line) -> void {
        auto const typed = line.typed();
        auto const text = line.take();
        if (text.is_none()) {
            // Error level: a script reading this console fails on it.
            logz4::LogDomain<"kshell"> domain;
            log::error("nothing ran: the line has {} characters, and the shell takes at most {}",
                       typed, LineBuffer::CAPACITY);
            return;
        }
        dispatch(text.value());
    }

    auto shell_main() -> i32 {
        console_write("\n", 1);
        constexpr char PROMPT[] = "kshell> ";
        console_write(PROMPT, sizeof(PROMPT) - 1);

        LineBuffer line;
        char chunk[32];
        for (;;) {
            usize actual = 0;
            auto const status = ours::platform::debug_console_read(chunk, sizeof(chunk), &actual);
            if (status == ours::Status::NotSupported) {
                return 0;
            }
            if (status != ours::Status::Ok) {
                continue;
            }

            for (usize i = 0; i < actual; ++i) {
                char const c = chunk[i];
                if (c == '\r' || c == '\n') {
                    console_write("\n", 1);
                    end_line(line);
                    console_write(PROMPT, sizeof(PROMPT) - 1);
                    continue;
                }
                if (c == 8 || c == 127) { // backspace / delete
                    if (line.pop()) {
                        console_write("\b \b", 3);
                    }
                    continue;
                }
                if (c >= 32 && c < 127) {
                    line.push(c);
                    console_write(&c, 1);
                }
            }
        }
    }

    auto spawn() -> void {
        // Everything bringing the console up says, including whatever
        // Thread::spawn() logs on the shell's behalf, is kshell's.
        logz4::LogDomain<"kshell"> domain;

        if (!ours::boot::options().shell()) {
            log::info("not started ({} is off)", ours::boot::BootOptions::SHELL_OPTION);
            return;
        }

        auto *thread = ours::task::Thread::spawn(
            "kshell", [](void *) -> i32 { return shell_main(); }, nullptr,
            ours::task::DEFAULT_PRIORITY);
        if (thread == nullptr) {
            log::warn("failed to spawn console thread");
            return;
        }

        [[maybe_unused]]
        auto const detached = thread->detach();
        DEBUG_ASSERT(ours::Status::Ok == detached);
        auto _ = thread->resume();
        log::info("console ready (interrupt-driven RX)");
    }

    GKTL_INIT_HOOK(KShellInit, spawn, gktl::InitLevel::Platform)
} // namespace
} // namespace kshell
