/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// A user-mode command shell that talks to the kernel only through the vDSO.
///
/// It provides a prompt, bounded line editing, built-ins, and programs run in the foreground or, with
/// a final `&`, in the background. The syscall checks below run before the prompt, so boot
/// verification exercises the same kernel boundary. Its system calls are the vDSO's entries, ours_*
/// from <ours/vdso.hpp>, called directly, the checks of the raw ABI (bad pointers, option words)
/// among them.
///
/// It runs on the runtime (//system/lib/ort): the entry point is the runtime's, which reads the
/// processargs message this program was started with and calls main. What main finds among the
/// startup handles says who started it and how it starts programs:
///
///   - on dev, the root (init) starts it as a component of meta/root.cm, from its
///     manifest, shell.cm: a namespace with /boot and /svc, which fsio binds; a
///     duplicate of the root job; the vDSO's VMO and its root region. It runs a
///     command by spawning /boot/bin/<name> through the root's
///     ours.process.Launcher (fsio::spawn(), design D12), and asks /svc's
///     ours.resource.Debug for the System Debug resource it reads serial input
///     with (D19);
///   - on dev.dbg_1, userboot starts it directly, with no root: the root job, the
///     BootFS, VMEX, the vDSO's VMO, the Debug resource and its root region. It
///     starts BootFS programs with the launch library itself.
///
/// The C library it links is mem* and strlen (//system/lib/libc), and check_libc() is where this
/// program makes sure it is there and right.

#include <ours/process_args.hpp>
#include <ours/resource.hpp>
#include <ours/rights.hpp>
#include <ours/signals.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>
#include <iterator>
#include <limits>
#include <span>
#include <string_view>

#include <cstring>

#include "programs.hpp"
#include "shell_input.hpp"
#include "shell_jobs.hpp"
#include "shell_launcher.hpp"
#include "shell_stats.hpp"
#include "shell_tests.hpp"
#include <app/text.hpp>
#include <bootfs/format.hpp>
#include <bootfs/view.hpp>
#include <fsio/fsio.hpp>
#include <launch/bootfs.hpp>
#include <launch/launch.hpp>
#include <launch/program.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ort/startup.hpp>
#include <prot/io.hpp>
#include <prot/resource.hpp>
#include <prot/resource_client.hpp>
#include <wire/wire.hpp>

namespace {
using shell::Command;
using shell::JobTable;
using shell::Launcher;
using shell::spells;
using shell::Starter;

/// Where the root binds the BootFS in this shell's namespace on dev
/// (shell.cm's use of `boot`), and so where its programs are: /boot/bin.
constexpr std::string_view BOOT_PATH{"/boot"};
constexpr std::string_view BOOT_PREFIX{"/boot/"};

/// The kshell command registry, fetched into this program's own memory. Sized rather than grown:
/// there is no allocator in this image. NoSpace comes back when the registry outgrows it, and the
/// part that fits is still shown.
class Registry {
  public:
    auto fetch() -> ours::Status {
        return ours::command_list(m_text, sizeof(m_text));
    }

    /// Up to the first NUL, or the whole buffer if there is none. Bounded,
    /// because the kernel wrote it: it promises a terminator, and this does
    /// not depend on the promise.
    [[nodiscard]]
    auto text() const -> std::string_view {
        auto const end = std::find(std::begin(m_text), std::end(m_text), '\0');
        return {m_text, static_cast<usize>(end - std::begin(m_text))};
    }

  private:
    char m_text[2048] = {};
};

constexpr std::string_view BANNER{"ours shell: user-mode serial command shell"};

/// Prints "<what><status name>" on a line of its own.
auto report(std::string_view const what, ours::Status const status) -> void {
    auto _ = ort::debug_line({what, std::string_view{ours::to_string(status)}});
}

/// Whether the namespace the runtime handed this process, which fsio::install()
/// bound, has a directory at exactly |path|.
auto is_bound(std::string_view const path) -> bool {
    auto const &installed = fsio::installed_namespace();
    for (usize index = 0; index < installed.size(); ++index) {
        if (auto const entry = installed.entry(index); entry.is_some() && entry->path == path) {
            return true;
        }
    }
    return false;
}

/// Reads the BootFS header through vmo_read and says how many files it holds. Only the shell
/// userboot starts has a BootFS; on dev the root keeps it, and serves it as /boot.
auto describe_bootfs(ours::Uandle const bootfs) -> void {
    if (bootfs == ours::Uandle::Invalid) {
        auto _ = ort::debug_line("shell: started without a BootFS");
        return;
    }
    bootfs::Header header{};
    if (auto const status = ours::vmo_read(bootfs, &header, 0, sizeof(header));
        status != ours::Status::Ok) {
        report("shell: reading the BootFS header = ", status);
        return;
    }
    if (header.magic != bootfs::Header::MAGIC) {
        auto _ = ort::debug_line("shell: the BootFS header has the wrong magic");
        return;
    }
    char count[10];
    auto _ =
        ort::debug_line({"shell: bootfs has ", ort::decimal(header.file_count, count), " entries"});
}

/// The `ls` built-in on dbg_1: every file's flat BootFS name, from the
/// BootFS mapping in Starter::bootfs_file -- the library's where the shell
/// has one, its own read-only map_bootfs() otherwise -- checked by
/// bootfs::View on the way.
auto list_bootfs(std::span<u8 const> const bootfs_file) -> ours::Status {
    auto const view = bootfs::View::from({bootfs_file.data(), bootfs_file.size()});
    if (view.is_err()) {
        return view.unwrap_err();
    }
    for (u32 index = 0; index < view.unwrap().file_count(); ++index) {
        auto _ = ort::debug_line(view.unwrap().file_name(index));
    }
    return ours::Status::Ok;
}

/// The `ls` built-in on dev (design D29): the entries of one directory of
/// the namespace, |path|, through Directory.ReadDirents, one name a line, a
/// directory's with a '/' after it. "." is left out, as ls leaves it out
/// without -a. |path| is absolute: there is no working directory, so fsio
/// answers NotFound for any other.
auto list_directory(std::string_view const path) -> ours::Status {
    using ours::Status;
    using prot::io::Flags;

    auto const opened = fsio::open(path, Flags::ProtocolDirectory | Flags::PermEnumerate);
    if (opened.is_err()) {
        return opened.unwrap_err();
    }
    auto const directory = opened.unwrap();
    auto status = Status::Ok;
    std::array<u8, prot::io::MAX_BUF> buffer{};
    for (auto done = false; !done;) {
        auto const read = fsio::read_dirents(directory, buffer);
        if (read.is_err()) {
            status = read.unwrap_err();
            break;
        }
        // Every entry has been read once a call fills nothing.
        done = read.unwrap() == 0;
        auto reader = prot::io::DirentReader(std::span{buffer}.first(read.unwrap()));
        for (auto next = reader.next(); !done; next = reader.next()) {
            if (next.is_err()) {
                status = next.unwrap_err();
                done = true;
                break;
            }
            if (next->is_none()) {
                break;
            }
            auto const &dirent = next->value();
            if (dirent.name == ".") {
                continue;
            }
            std::string_view suffix;
            if (dirent.type == prot::io::DirentType::Directory) {
                suffix = "/";
            }
            auto _ = ort::debug_line({dirent.name, suffix});
        }
    }
    // Close's answer adds nothing to the listing's; the handle goes either
    // way.
    auto _ = fsio::close(directory);
    return status;
}

/// The launcher's reports, on the debug console: why it refused or failed,
/// and where it bound each of the program's imports. The bound values are
/// what a fault through a wrongly bound slot needs beside its register dump.
/// The kernel logs them for the programs it starts; for the launcher's,
/// nothing else would.
auto print_launch_report(void *, elfload::Report const &report) -> void {
    std::string_view prefix{"shell: launch: "};
    if (report.severity == elfload::Severity::Error) {
        prefix = "shell: launch failed: ";
    }
    std::string_view separator;
    std::string_view name;
    if (!report.name.empty()) {
        separator = ": ";
        name = {report.name.data(), report.name.size()};
    }
    char text[18];
    std::string_view space;
    std::string_view value;
    if (report.value.is_some()) {
        space = " ";
        value = ort::hex(report.value.value(), text);
    }
    auto _ = ort::debug_line(
        {prefix, {report.what.data(), report.what.size()}, separator, name, space, value});
}

/// The launcher (launch::make_bootfs_launcher()): the BootFS mapped and made
/// executable with vmex, and the vDSO found in it. An invalid `executable`
/// means program launching is unavailable, while the shell's built-ins
/// remain usable. The library says which step failed (print_launch_report());
/// this adds the verdict K23's check reads.
auto make_launcher(ours::Uandle const bootfs, ours::Uandle const vmex, ours::Uandle const vdso,
                   ours::Uandle const vma) -> Launcher {
    if (bootfs == ours::Uandle::Invalid || vmex == ours::Uandle::Invalid ||
        vdso == ours::Uandle::Invalid || vma == ours::Uandle::Invalid) {
        auto _ = ort::debug_line(
            "shell: launcher checks FAILED (missing BootFS, vmex, vDSO or VmaRoot)");
        return {};
    }
    auto made = launch::make_bootfs_launcher(bootfs, vmex, vdso, vma,
                                             {.report = print_launch_report, .context = nullptr});
    if (made.is_err()) {
        report("shell: launcher checks FAILED, setting the launcher up = ", made.unwrap_err());
        return {};
    }
    return made.unwrap();
}

/// Starts |name| from the BootFS under |job| with the launcher, |bootstrap|
/// as its one handle, consumed whatever the answer
/// (launch::launch_from_bootfs()).
auto launch_program(Launcher const &launcher, ours::Uandle const job, std::string_view const name,
                    ours::Uandle const bootstrap) -> ustl::Result<launch::Started, ours::Status> {
    return launch::launch_from_bootfs(launcher, job, name, bootstrap,
                                      {.report = print_launch_report, .context = nullptr});
}

auto launch_for_tests(void *const context, ours::Uandle const job, std::string_view const name,
                      ours::Uandle const bootstrap) -> ustl::Result<launch::Started, ours::Status> {
    auto const *const launcher = static_cast<Launcher const *>(context);
    return launch_program(*launcher, job, name, bootstrap);
}

/// A line and the NUL split_words() ends it with.
constexpr usize SHELL_LINE_BYTES = shell::MAX_LINE_SIZE + 1;
constexpr usize SHELL_ARG_MAX = 16;

/// Room for any command's path: /boot/ on dev, the directory, a `/`, and a
/// word of a line.
using CommandPath =
    char[BOOT_PREFIX.size() + user_programs::DIRECTORY.size() + 1 + SHELL_LINE_BYTES];

/// The path |command| runs from, built in |path| when it is not |command| itself: a BootFS name on
/// dbg_1, where |root| is empty, and a namespace path under |root|, "/boot/", on dev.
///
/// A command with a `/` in it is a path and is taken as typed: on dev, an absolute path in the
/// namespace (design D29). Any other is looked up in the directory programs install to
/// (user_programs::DIRECTORY, "bin"), a PATH of one entry: `shell` runs bin/shell, /boot/bin/shell
/// on dev. Nothing else is searched: the other top-level files are the vDSO, manifests and
/// configuration, which no command names, and a fallback would only turn a mistyped program name
/// into an attempt to run one of them.
auto command_path(std::string_view const root, std::string_view const command, CommandPath &path)
    -> std::string_view {
    if (command.find('/') != std::string_view::npos) {
        return command;
    }
    auto const directory = user_programs::DIRECTORY;
    auto const size = root.size() + directory.size() + 1 + command.size();
    if (size > sizeof(path)) {
        return {};
    }
    std::memcpy(path, root.data(), root.size());
    std::memcpy(path + root.size(), directory.data(), directory.size());
    path[root.size() + directory.size()] = '/';
    std::memcpy(path + root.size() + directory.size() + 1, command.data(), command.size());
    return {path, size};
}

/// Starts |path| under |job| with the library, |args| as its argv: the
/// launch, then the processargs on the bootstrap channel with the program's
/// root region and its handle to itself. Failures are reported here. dbg_1's
/// way.
auto start_with_library(Launcher const &launcher, ours::Uandle const job,
                        std::string_view const path, std::span<std::string_view const> const args)
    -> ustl::Result<ours::Uandle, ours::Status> {
    using ours::Status;

    ours::Uandle bootstrap = ours::Uandle::Invalid;
    ours::Uandle bootstrap_there = ours::Uandle::Invalid;
    if (auto const status =
            ours::channel_create(ours::ChannelCreateOptions::None, &bootstrap, &bootstrap_there);
        status != Status::Ok) {
        report("shell: launch channel_create = ", status);
        return ustl::err(status);
    }

    auto const started = launch_program(launcher, job, path, bootstrap_there);
    if (started.is_err()) {
        auto _ = ours::uandle_close(bootstrap);
        return ustl::err(started.unwrap_err());
    }
    auto const child = started.unwrap();

    u8 message[512];
    u32 length = 0;
    u32 const infos[] = {ours::uandle_info(ours::HandleType::VmaRoot, 0),
                         ours::uandle_info(ours::HandleType::ProcSelf, 0)};
    if (auto const status = ours::encode_process_args(message, infos, args, {}, {}, &length);
        status != Status::Ok) {
        report("shell: encoding program processargs = ", status);
        auto _ = ours::uandle_close(bootstrap);
        auto _ = ours::uandle_close(child.root_vma);
        auto _ = ours::uandle_close(child.process);
        return ustl::err(status);
    }
    // The program's handle to itself: a duplicate with every right, since
    // this keeps |child.process| to wait for it.
    auto self = ours::Uandle::Invalid;
    if (auto const status = ours::uandle_duplicate(child.process, ours::Rights::SameRights, &self);
        status != Status::Ok) {
        report("shell: duplicating the program's process handle = ", status);
        auto _ = ours::uandle_close(bootstrap);
        auto _ = ours::uandle_close(child.root_vma);
        auto _ = ours::uandle_close(child.process);
        return ustl::err(status);
    }

    ours::Uandle handles[] = {child.root_vma, self};
    auto const written = ours::channel_write(bootstrap, ours::ChannelWriteOptions::None, message,
                                             length, handles, static_cast<u32>(std::size(handles)));
    auto _ = ours::uandle_close(bootstrap);
    if (written != Status::Ok) {
        report("shell: writing program processargs = ", written);
        auto _ = ours::uandle_close(child.process);
        return ustl::err(written);
    }
    return ustl::ok(child.process);
}

/// Starts the typed command |args|: on dev, spawned through the root's ours.process.Launcher with a
/// clone of this shell's namespace, with fsio::spawn() (design D12); on dbg_1, started with the
/// library.
///
/// Returns:
///   - NONE: it was not started, and why has been printed.
auto start_command(Starter const &starter, ours::Uandle const job,
                   std::span<std::string_view const> const args) -> ustl::Option<ours::Uandle> {
    // argv[0] stays as typed; only the lookup takes the full name.
    CommandPath path_buffer;
    std::string_view root;
    if (starter.component) {
        root = BOOT_PREFIX;
    }
    auto const path = command_path(root, args[0], path_buffer);
    if (path.empty()) {
        auto _ = ort::debug_line("shell: command name too long");
        return ustl::NONE;
    }

    if (starter.component) {
        // The Launcher adds the root region and the vDSO; the command gets
        // argv, a duplicate of |job| and this shell's namespace, cloned.
        auto const spawned = fsio::spawn(job, path, args);
        if (spawned.is_err()) {
            report("shell: launch failed: ", spawned.unwrap_err());
            return ustl::NONE;
        }
        return ustl::some(*spawned);
    }
    auto const started = start_with_library(starter.library, job, path, args);
    if (started.is_err()) {
        return ustl::NONE;
    }
    return ustl::some(*started);
}

/// Waits for |process|, which runs the command |name|, to end, and closes it. A command that ends
/// with a code other than 0 says so.
auto wait_for_command(ours::Uandle const process, std::string_view const name) -> void {
    using ours::Signals;
    using ours::Status;

    auto observed = Signals::None;
    if (auto const status =
            ours::object_wait_one(process, Signals::Terminated, ours::INSTANT_INFINITE, &observed);
        status != Status::Ok) {
        report("shell: waiting for program = ", status);
    } else if (auto const exit_code = shell::exit_code_of(process); exit_code.is_err()) {
        report("shell: reading the program's exit code = ", exit_code.unwrap_err());
    } else if (*exit_code != 0) {
        char code[21];
        auto _ = ort::debug_line(
            {"shell: ", name, " exited with ", ort::signed_decimal(*exit_code, code)});
    }
    auto _ = ours::uandle_close(process);
}

/// Runs the program |command| names, and waits for it unless it is to run in the background, where
/// |jobs| follows it.
auto run_program(Starter const &starter, ours::Uandle const job, JobTable &jobs,
                 Command const &command) -> void {
    if (job == ours::Uandle::Invalid || !starter.can_start()) {
        auto _ = ort::debug_line("shell: program launching is unavailable");
        return;
    }
    // Before the start: a program that is running has to have a place.
    if (command.in_background && !jobs.make_room()) {
        auto _ = ort::debug_line("shell: too many jobs; wait for one to end");
        return;
    }
    auto const process = start_command(starter, job, command.args);
    if (process.is_none()) {
        return;
    }
    if (!command.in_background) {
        wait_for_command(*process, command.args[0]);
        return;
    }
    auto const added = jobs.add(*process, command.args);
    if (added.is_err()) {
        report("shell: the program runs, but not as a job: ", added.unwrap_err());
        return;
    }
    auto _ = ort::debug_line({"[", app::format_u64(*added).view(), "]"});
}

auto split_words(char *const line, std::string_view *const words, usize const capacity) -> usize {
    auto *cursor = line;
    usize count = 0;
    while (*cursor != '\0' && count < capacity) {
        while (*cursor == ' ' || *cursor == '\t') {
            ++cursor;
        }
        if (*cursor == '\0') {
            break;
        }
        auto *const start = cursor;
        while (*cursor != '\0' && *cursor != ' ' && *cursor != '\t') {
            ++cursor;
        }
        words[count++] = {start, static_cast<usize>(cursor - start)};
        if (*cursor != '\0') {
            *cursor++ = '\0';
        }
    }
    while (*cursor == ' ' || *cursor == '\t') {
        ++cursor;
    }
    if (*cursor != '\0') {
        return capacity + 1;
    }
    return count;
}

/// Does what |command| asks for, and returns whether that is to leave the shell.
auto dispatch_command(Starter const &starter, ours::Uandle const job, JobTable &jobs,
                      Command const &command) -> bool {
    auto const args = command.args;
    auto const count = args.size();
    if (count == 0) {
        return false;
    }
    // A built-in is this program's own work, so there is none to leave to the background.
    if (command.in_background) {
        run_program(starter, job, jobs, command);
        return false;
    }
    if (args[0] == "exit") {
        // The programs listed run on without the shell.
        jobs.report_ended();
        jobs.show_running();
        return true;
    }
    if (args[0] == "jobs") {
        if (count > 1) {
            auto _ = ort::debug_line("shell: usage: jobs");
            return false;
        }
        jobs.report_ended();
        jobs.show_running();
        return false;
    }
    if (args[0] == "wait") {
        if (count == 1) {
            jobs.wait_for_all();
            return false;
        }
        auto const number = app::parse_u64(args[1]);
        if (count > 2 || number.is_none()) {
            auto _ = ort::debug_line("shell: usage: wait [job number]");
            return false;
        }
        jobs.wait_for(*number);
        return false;
    }
    if (args[0] == "help") {
        if (starter.component) {
            auto _ = ort::debug_line("shell: builtins: help ls [directory] stats [name] echo "
                                     "commands clear jobs wait [job] exit; other names run "
                                     "/boot/bin programs, in the background with a final &");
        } else {
            auto _ = ort::debug_line("shell: builtins: help ls echo commands clear jobs wait [job] "
                                     "exit; other names run BootFS programs, in the background "
                                     "with a final &");
        }
        return false;
    }
    if (args[0] == "clear") {
        auto _ = ort::debug_write("\x1b[2J\x1b[H");
        return false;
    }
    if (args[0] == "ls") {
        // dbg_1 keeps its flat BootFS names (D29); dev lists one directory
        // of its namespace, /boot unless another is named.
        if (!starter.component) {
            if (auto const status = list_bootfs(starter.bootfs_file); status != ours::Status::Ok) {
                report("shell: listing BootFS = ", status);
            }
            return false;
        }
        if (count > 2) {
            auto _ = ort::debug_line("shell: usage: ls [directory]");
            return false;
        }
        auto path = BOOT_PATH;
        if (count == 2) {
            path = args[1];
        }
        if (auto const status = list_directory(path); status != ours::Status::Ok) {
            auto _ = ort::debug_line(
                {"shell: ls ", path, ": ", std::string_view{ours::to_string(status)}});
        }
        return false;
    }
    if (args[0] == "echo") {
        char output[SHELL_LINE_BYTES] = {};
        usize output_size = 0;
        for (usize index = 1; index < count; ++index) {
            if (index > 1) {
                output[output_size++] = ' ';
            }
            for (auto const byte: args[index]) {
                output[output_size++] = byte;
            }
        }
        auto _ = ort::debug_line(std::string_view{output, output_size});
        return false;
    }
    if (args[0] == "stats") {
        if (count > 2) {
            auto _ = ort::debug_line("shell: usage: stats [counter or group]");
            return false;
        }
        std::string_view name;
        if (count == 2) {
            name = args[1];
        }
        shell::show_stats(name);
        return false;
    }
    if (args[0] == "commands") {
        static Registry REGISTRY;
        auto const status = REGISTRY.fetch();
        auto _ = ort::debug_line("--- kernel commands ---");
        auto _ = ort::debug_write(REGISTRY.text());
        if (status != ours::Status::Ok && status != ours::Status::NoSpace) {
            report("shell: command_list = ", status);
        }
        return false;
    }
    run_program(starter, job, jobs, command);
    return false;
}

auto interactive_shell(ours::Uandle const debug_resource, ours::Uandle const vma,
                       ours::Uandle const job, Starter const &starter) -> int {
    using ours::Status;

    constexpr std::string_view PROMPT{"ours> "};
    auto jobs = JobTable{};
    // A job's end is said here and not when it happens, which could be in the middle of a line.
    auto const prompt = [&] {
        jobs.report_ended();
        auto _ = ort::debug_write(PROMPT);
    };
    char line[SHELL_LINE_BYTES] = {};
    char input[ours::MAX_DEBUG_READ] = {};
    usize line_size = 0;
    auto line_overflow = false;
    shell::Input source{debug_resource};
    // Serial is read meanwhile: a keyboard driver that never answers takes nothing with it.
    auto _ = source.open_keyboard(vma);
    auto _ = ort::debug_write(PROMPT);

    for (;;) {
        auto const typed = source.read(input);
        if (typed.is_err()) {
            report("shell: reading input = ", typed.unwrap_err());
            return 1;
        }
        auto const actual = typed.unwrap();
        if (actual > sizeof(input)) {
            auto _ = ort::debug_line("shell: an input read returned an invalid byte count");
            return 1;
        }
        if (source.take_keyboard_ready()) {
            auto _ = ort::debug_write("\n");
            auto _ = ort::debug_line("shell: keyboard ready");
            auto _ = ort::debug_write(PROMPT);
            auto _ = ort::debug_write({line, line_size});
        }

        for (usize index = 0; index < actual; ++index) {
            auto const byte = input[index];
            if (byte == '\n') {
                auto _ = ort::debug_write("\n");
                if (line_overflow) {
                    auto _ = ort::debug_line("shell: command line is too long");
                } else {
                    line[line_size] = '\0';
                    auto words = std::array<std::string_view, SHELL_ARG_MAX>{};
                    auto const count = split_words(line, words.data(), words.size());
                    if (count > words.size()) {
                        auto _ = ort::debug_line("shell: too many command arguments");
                    } else if (auto const command = Command::parse(std::span{words}.first(count));
                               command.is_none()) {
                        auto _ = ort::debug_line("shell: & goes after a command, at the end of "
                                                 "the line");
                    } else if (dispatch_command(starter, job, jobs, *command)) {
                        return 0;
                    }
                }
                line_size = 0;
                line_overflow = false;
                prompt();
                continue;
            }
            if (byte == 3) {
                line_size = 0;
                line_overflow = false;
                auto _ = ort::debug_write("^C\n");
                prompt();
                continue;
            }
            if (byte == '\b' || byte == 127) {
                if (line_size != 0) {
                    --line_size;
                    line_overflow = false;
                    auto _ = ort::debug_write("\b \b");
                }
                continue;
            }
            if (byte == '\t') {
                // Only the one argument of `stats` is completed.
                constexpr std::string_view STATS{"stats "};
                auto const typed = std::string_view{line, line_size};
                if (line_overflow || !typed.starts_with(STATS) ||
                    typed.substr(STATS.size()).contains(' ')) {
                    continue;
                }
                auto const completed = shell::complete_stats(typed.substr(STATS.size()));
                if (completed.added.size() + line_size < sizeof(line)) {
                    std::ranges::copy(completed.added, line + line_size);
                    line_size += completed.added.size();
                    if (completed.listed) {
                        auto _ = ort::debug_write(PROMPT);
                        auto _ = ort::debug_write({line, line_size});
                    } else {
                        auto _ = ort::debug_write(completed.added);
                    }
                }
                continue;
            }
            if (byte >= 32 && byte < 127) {
                if (line_size + 1 < sizeof(line)) {
                    line[line_size++] = byte;
                    auto _ = ort::debug_write(std::string_view{&byte, 1});
                } else {
                    line_overflow = true;
                }
            }
        }
    }
}
} // namespace

/// Finding the system calls is not this program's problem: the calls below
/// are undefined symbols that the kernel binds to the vDSO's definitions while
/// it loads this image (elfload::Binder).
auto main(int, char **) -> int {
    auto _ = ort::debug_line(BANNER);

    // The namespace first: on dev the root gave this shell /boot and /svc as
    // NsDir handles, which the runtime bound before main, through fsio's
    // start hook; install() answers how that went. On dbg_1 there are none,
    // and nothing is bound.
    if (auto const status = fsio::install(); status != ours::Status::Ok) {
        report("shell: installing the namespace FAILED: ", status);
    }
    // What tells the two images apart is what this shell was handed: on dev
    // a namespace with /boot in it, on dbg_1 the BootFS and VMEX (design
    // "Events: dev.dbg_1").
    auto const component = is_bound(BOOT_PATH);
    auto const job = ort::take_startup_handle(ours::HandleType::JobDefault, 0);
    auto const bootfs = ort::take_startup_handle(ours::HandleType::VmoBootfs, 0);
    // VMEX lets the shell make BootFS-backed program images executable. Only
    // where userboot started it (dbg_1): on dev the root alone holds VMEX,
    // and the files it serves under /boot/bin are executable already.
    auto const vmex = ort::take_startup_handle(ours::HandleType::SystemResource,
                                               u16(ours::RSRC_SYSTEM_VMEX_BASE));
    // The vDSO's VMO is what the launcher maps into each process it starts.
    auto const vdso_vmo = ort::take_startup_handle(ours::HandleType::VmoVdso, 0);
    auto const time_page = ort::take_startup_handle(ours::HandleType::VmoTimePage, 0);
    auto const clock_page = ort::take_startup_handle(ours::HandleType::VmoClockPage, 0);
    // The Debug resource, for serial input: a startup handle where userboot
    // started this shell, and through /svc where the root did, which hands
    // it to nobody at start (D19).
    auto debug_resource = ort::take_startup_handle(ours::HandleType::SystemResource,
                                                   u16(ours::RSRC_SYSTEM_DEBUG_BASE));
    // The roots of the interrupt lines and of the I/O ports, which userboot
    // hands on and the root keeps: only the resource checks look at them.
    auto const irq = ort::take_startup_handle(ours::HandleType::IrqResource, 0);
    auto const ioport = ort::take_startup_handle(ours::HandleType::IoportResource, 0);
    // The SAMPLING resource: a startup handle where userboot started this
    // shell, which hands on what the kernel minted; from /svc where the root
    // did, which serves it to the components whose manifests use it.
    auto sampling = ort::take_startup_handle(ours::HandleType::SystemResource,
                                             u16(ours::RSRC_SYSTEM_SAMPLING_BASE));
    // The root VMA, which whoever started this put in the processargs.
    auto const vma = ort::take_startup_handle(ours::HandleType::VmaRoot, 0);
    if (component) {
        auto _ = ort::debug_line("shell: started by the root, with /boot and /svc");
        if (auto const fetched = prot::resource::get(prot::resource::DEBUG_PROTOCOL);
            fetched.is_ok()) {
            debug_resource = fetched.unwrap();
        } else {
            report("shell: Debug.Get FAILED: ", fetched.unwrap_err());
        }
        if (auto const fetched = prot::resource::get(prot::resource::SAMPLING_PROTOCOL);
            fetched.is_ok()) {
            sampling = fetched.unwrap();
        } else {
            report("shell: Sampling.Get FAILED: ", fetched.unwrap_err());
        }
    } else {
        auto _ = ort::debug_line("shell: started by userboot");
    }
    if (vmex != ours::Uandle::Invalid) {
        auto _ = ort::debug_line("shell: vmex resource ok");
    } else {
        auto _ = ort::debug_line("shell: started without vmex");
    }

    auto shell_job = ours::Uandle::Invalid;
    if (job != ours::Uandle::Invalid) {
        if (auto const status = ours::uandle_duplicate(job, ours::Rights::SameRights, &shell_job);
            status != ours::Status::Ok) {
            report("shell: duplicating job for the command shell = ", status);
        }
    }

    describe_bootfs(bootfs);
    auto starter = Starter{.library = {}, .component = component, .bootfs_file = {}};
    // Not a component: started by userboot, with the BootFS and VMEX to
    // start programs with itself. make_launcher() says FAILED if they are
    // missing, since such a shell could start nothing.
    if (job != ours::Uandle::Invalid && !component) {
        starter.library = make_launcher(bootfs, vmex, vdso_vmo, vma);
        starter.library.time_page = time_page;
        starter.library.clock_page = clock_page;
    }
    auto &launcher = starter.library;
    shell::LaunchProgram test_launcher = nullptr;
    Launcher const *test_library = nullptr;
    if (launcher.executable != ours::Uandle::Invalid) {
        test_launcher = launch_for_tests;
        test_library = &launcher;
    }
    shell::tests::Inputs const test_inputs{
        .job = job,
        .bootfs = bootfs,
        .vmex = vmex,
        .vdso = vdso_vmo,
        .vma = vma,
        .irq = irq,
        .ioport = ioport,
        .sampling = sampling,
        .launch_program = test_launcher,
        .launcher_context = &launcher,
        .library = test_library,
        .component = component,
    };
    shell::tests::run(test_inputs);

    static Registry REGISTRY;
    auto const status = REGISTRY.fetch();

    auto _ = ort::debug_line("--- commands ---");
    auto _ = ort::debug_write(REGISTRY.text());
    if (status == ours::Status::NoSpace) {
        auto _ = ort::debug_line("(truncated: the registry outgrew this program's buffer)");
    } else if (status != ours::Status::Ok) {
        auto _ = ort::debug_line("(command_list failed)");
    }
    auto _ = ort::debug_line("--- end ---");

    if (debug_resource == ours::Uandle::Invalid) {
        if (launcher.executable != ours::Uandle::Invalid) {
            auto _ = ours::uandle_close(launcher.executable);
        }
        if (shell_job != ours::Uandle::Invalid) {
            auto _ = ours::uandle_close(shell_job);
        }
        return 0;
    }
    // The BootFS for `ls` on dbg_1: the library's mapping when there is one,
    // and a read-only mapping of the shell's own otherwise. dev lists its
    // namespace instead.
    if (launcher.executable != ours::Uandle::Invalid) {
        starter.bootfs_file = launcher.bootfs_file;
    } else if (!component && bootfs != ours::Uandle::Invalid && vma != ours::Uandle::Invalid) {
        if (auto const mapped = launch::map_bootfs(
                bootfs, vma, {.report = print_launch_report, .context = nullptr});
            mapped.is_ok()) {
            starter.bootfs_file = mapped.unwrap();
        } else {
            report("shell: mapping the BootFS for ls = ", mapped.unwrap_err());
        }
    }
    auto const result = interactive_shell(debug_resource, vma, shell_job, starter);
    if (launcher.executable != ours::Uandle::Invalid) {
        auto _ = ours::uandle_close(launcher.executable);
    }
    if (shell_job != ours::Uandle::Invalid) {
        auto _ = ours::uandle_close(shell_job);
    }
    return result;
}
