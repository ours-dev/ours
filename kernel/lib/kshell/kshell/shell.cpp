/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// A minimal serial-interactive shell over the gktl command registry: a bring-up console that reads
// COM1 lines and dispatches them, which is also how the sampling profiler is driven in automated
// runs.
#include <ours/boot/options.hpp>
#include <ours/task/thread.hpp>
#include <ours/time/clock.hpp>

#include <arch/x86/io.hpp>
#include <gktl/command.hpp>
#include <gktl/init_hook.hpp>
#include <kshell/command_words.hpp>
#include <kshell/line_buffer.hpp>
#include <logz4/domain.hpp>
#include <logz4/log.hpp>
#include <ustl/fmt/format_to.hpp>

namespace kshell {
namespace {
    constexpr std::uint16_t COM1_PORT = 0x3F8;

    auto serial_putc(char c) -> void {
        while ((arch::inb(COM1_PORT + 5) & 0x20) == 0) {
        }
        arch::outb(COM1_PORT, static_cast<std::uint8_t>(c));
    }

    auto serial_write(char const *s, std::size_t n) -> void {
        for (std::size_t i = 0; i < n; ++i) {
            serial_putc(s[i]);
        }
    }

    auto serial_read_ready() -> bool {
        return (arch::inb(COM1_PORT + 5) & 0x01) != 0;
    }

    auto serial_getc() -> char {
        return static_cast<char>(arch::inb(COM1_PORT));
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
            //
            // Debug, not info: one line per command is noise at the prompt. It earns its place when
            // a command seems to do nothing: this line shows what the shell parsed and handed over.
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
        serial_write("\n", 1);
        char prompt[] = "kshell> ";
        serial_write(prompt, sizeof(prompt) - 1);

        LineBuffer line;
        for (;;) {
            if (!serial_read_ready()) {
                auto _ = ours::task::Thread::Current::sleep_for(ours::Milliseconds(10),
                                                                ours::task::Interruptible::No);
                continue;
            }

            char const c = serial_getc();
            if (c == '\r' || c == '\n') {
                serial_write("\n", 1);
                end_line(line);
                serial_write(prompt, sizeof(prompt) - 1);
                continue;
            }
            if (c == 8 || c == 127) { // backspace / delete
                if (line.pop()) {
                    serial_write("\b \b", 3);
                }
                continue;
            }
            if (c >= 32 && c < 127) {
                line.push(c);
                serial_putc(c);
            }
        }
    }

    auto spawn() -> void {
        // Everything bringing the console up says, including whatever
        // Thread::spawn() logs on the shell's behalf, is kshell's.
        logz4::LogDomain<"kshell"> domain;

        // `kernel.shell` is off unless the image asks for it: this thread runs any registered
        // command, in ring 0, for whoever can write to COM1. So a kernel that carries the shell
        // still has to be told to run it.
        //
        // Checked here, when the thread would start, rather than by leaving the hook unregistered:
        // registration is a linker-section record and cannot depend on the command line, and not
        // linking the shell at all is the build's decision (kernel_shell_enabled), not the boot's.
        //
        // Said out loud rather than returning quietly, so "no prompt" is distinguishable from "no
        // shell".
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

        // spawn() builds a thread; it does not start one, so the console thread needs both calls
        // (every other caller pairs spawn() with them: kernel/top/main.cpp,
        // kernel/kernel/task/dpc.cpp).
        //
        // detach() as well as resume(): nothing joins this thread and it never returns, so leaving
        // it joinable only keeps a corpse nobody collects. detach() fails only for a thread that is
        // already Dead or that a join() has claimed, and one just spawned is neither; resume()
        // answers only Ok.
        [[maybe_unused]]
        auto const detached = thread->detach();
        DEBUG_ASSERT(ours::Status::Ok == detached);
        auto _ = thread->resume();
        log::info("console on COM1");
    }

    GKTL_INIT_HOOK(KShellInit, spawn, gktl::InitLevel::Platform)
} // namespace
} // namespace kshell
