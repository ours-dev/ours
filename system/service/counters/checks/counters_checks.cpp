/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// counters_checks -- the counters service checked from a client's side: this program is offered the
/// directory `counters` (r*) and nothing else, and reads the kernel's counters with the file calls.
///
/// What it holds is what a program that only wants to look at the counters would be given, so a pass
/// says the capability is enough and a refusal says it is not more than that: the tree lists its
/// groups and a group file, a counter reads as a decimal that moves when the kernel counts, a group
/// file reads a line a counter, and nothing can be written, found below a counter or walked from
/// a file. The counters are read once this program has made a VMO, since the kernel counts those, and
/// the second reading may not be below the first: the other programs of the image count too.
///
/// All checks passing, it prints `counters_checks: passed` and exits 0; a failed one prints a line
/// with FAILED, and the boot check refuses the boot.
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <string_view>

#include <counters/client.hpp>
#include <counters/file_text.hpp>
#include <counters/ids.hpp>
#include <fsio/fsio.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <prot/io.hpp>
#include <ustl/option.hpp>

namespace {
using ours::Status;
using ours::Uandle;
using prot::io::DirentType;
using prot::io::Flags;

constexpr auto PAGE = usize{4096};

/// The fewest counters the kernel is asked to have: it defines forty-eight, and a service that
/// lists a few has lost most of them.
constexpr auto FEWEST_COUNTERS = usize{40};

/// How many checks failed.
constinit u32 FAILURES = 0;

auto fail(std::string_view const what) -> void {
    FAILURES += 1;
    auto _ = ort::debug_line({"counters_checks: ", what, " FAILED"});
}

auto fail(std::string_view const what, Status const got, Status const expected) -> void {
    FAILURES += 1;
    auto _ = ort::debug_line({"counters_checks: ", what, " = ", ours::to_string(got), " (expected ",
                              ours::to_string(expected), ") FAILED"});
}

/// Checks that |what| answered |expected|; true when it did.
auto expect(std::string_view const what, Status const got, Status const expected) -> bool {
    if (got != expected) {
        fail(what, got, expected);
        return false;
    }
    return true;
}

template <typename T>
auto status_of(ustl::Result<T, Status> const &result) -> Status {
    if (result.is_ok()) {
        return Status::Ok;
    }
    return result.unwrap_err();
}

/// What an Open of |path| for |flags| answers. open() itself is Ok, since Open is one-way, and the
/// first call on the new connection reads the epitaph of a refused one.
auto refused(std::string_view const path, Flags const flags) -> Status {
    auto const opened = fsio::open(path, flags);
    if (opened.is_err()) {
        return opened.unwrap_err();
    }
    std::array<u8, 1> byte{};
    auto const status = status_of(fsio::read(opened.unwrap(), byte));
    auto _ = fsio::close(opened.unwrap());
    return status;
}

/// The whole of the file |path| as |text| holds it: one Read of it, which is how a group is read in
/// one pass. The length, or none after saying why not.
auto read_file(std::string_view const path, std::span<char> const text) -> ustl::Option<usize> {
    auto const file = fsio::open(path, Flags::PermReadBytes);
    if (!expect(path, status_of(file), Status::Ok)) {
        return ustl::none();
    }
    auto const read = fsio::read(file.unwrap(), counters::bytes_of(text));
    auto _ = fsio::close(file.unwrap());
    if (!expect(path, status_of(read), Status::Ok)) {
        return ustl::none();
    }
    return ustl::some(read.unwrap());
}

/// The value the counter file |path| reads: a decimal and a newline, nothing else.
auto value_of(std::string_view const path) -> ustl::Option<i64> {
    std::array<char, 64> text{};
    auto const size = read_file(path, text);
    if (size.is_none()) {
        return ustl::none();
    }
    auto const value = counters::parse_counter_file({text.data(), *size});
    if (value.is_none()) {
        auto _ = ort::debug_line({"counters_checks: ", path, ": not a decimal and a newline"});
        fail("a counter's text");
    }
    return value;
}

/// What a listing of |path| held.
struct Listing {
    bool dot_first = false;
    bool found = false;
    DirentType type = DirentType::Unknown;
};

/// Directory.ReadDirents on |path| to the end: "." comes first, as the server lists a directory, and
/// |name| is there with |type|, and |absent| is not.
auto check_listing(std::string_view const path, std::string_view const name, DirentType const type,
                   std::string_view const absent) -> void {
    auto const directory =
        fsio::open(path, Flags::ProtocolDirectory | Flags::PermEnumerate | Flags::PermReadBytes);
    if (!expect(path, status_of(directory), Status::Ok)) {
        return;
    }
    auto listing = Listing{};
    auto saw_absent = false;
    auto first = true;
    std::array<u8, prot::io::MAX_BUF> buffer{};
    for (;;) {
        auto const read = fsio::read_dirents(directory.unwrap(), buffer);
        if (!expect("read_dirents", status_of(read), Status::Ok) || read.unwrap() == 0) {
            break;
        }
        auto reader = prot::io::DirentReader(std::span{buffer}.first(read.unwrap()));
        for (auto next = reader.next(); next.is_ok() && next->is_some(); next = reader.next()) {
            auto const &dirent = next.unwrap().value();
            if (first) {
                listing.dot_first = dirent.name == ".";
                first = false;
            }
            if (dirent.name == name) {
                listing.found = true;
                listing.type = dirent.type;
            }
            if (dirent.name == absent) {
                saw_absent = true;
            }
        }
    }
    auto _ = fsio::close(directory.unwrap());
    if (!listing.dot_first) {
        fail("a listing does not begin with \".\"");
    }
    if (!listing.found || listing.type != type) {
        auto _ = ort::debug_line({"counters_checks: in ", path, ": ", name});
        fail("a listing lacks the entry above, or has it of the wrong type");
    }
    if (saw_absent) {
        auto _ = ort::debug_line({"counters_checks: in ", path, ": ", absent});
        fail("a listing has the entry above, which no directory has");
    }
}

/// Whether |name| is what a counter's name is spelled as in a group file: lower-case words joined by
/// dots and underscores, not beginning or ending with a dot.
auto is_counter_name(std::string_view const name) -> bool {
    if (name.empty() || name.front() == '.' || name.back() == '.') {
        return false;
    }
    return std::ranges::all_of(name, [](char const c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_';
    });
}

/// The group file |path|: every line is "<name> <number>", and there are |at_least| of them, among
/// them the lines |expected| name. Returns how many lines there are.
auto check_group(std::string_view const path, std::span<std::string_view const> const expected,
                 usize const at_least) -> usize {
    std::array<char, 8192> buffer{};
    auto const size = read_file(path, buffer);
    if (size.is_none()) {
        return 0;
    }
    auto const text = counters::GroupText::parse({buffer.data(), *size});
    if (text.is_none()) {
        auto _ = ort::debug_line({"counters_checks: ", path});
        fail("a group file has a line that is not a name and a number, or no newline at its end");
        return 0;
    }
    auto lines = usize{0};
    auto found = usize{0};
    for (auto const line: text->lines()) {
        if (!is_counter_name(line.name)) {
            auto _ = ort::debug_line({"counters_checks: ", path, ": ", line.name});
            fail("a group file's line names what is not a counter");
            return lines;
        }
        lines += 1;
        found += static_cast<usize>(std::ranges::count(expected, line.name));
    }
    if (lines < at_least) {
        auto _ = ort::debug_line({"counters_checks: ", path});
        fail("a group file lists fewer counters than the group has");
    }
    if (found != expected.size()) {
        auto _ = ort::debug_line({"counters_checks: ", path});
        fail("a group file lacks a counter it must have");
    }
    return lines;
}

/// The kernel counts the VMOs made, and a counter read once this program has made one is above the
/// one read before: the file says what the counter is now, and not what it was at an open. The
/// other programs may count as well, so more is fine.
auto check_live() -> void {
    constexpr auto CREATES = std::string_view{"/counters/dispatcher/vmo/create"};
    auto const before = value_of(CREATES);
    if (before.is_none()) {
        return;
    }
    if (*before <= 0) {
        fail("dispatcher.vmo.create is not above 0, and the image made VMOs to get here");
    }
    auto vmo = Uandle::Invalid;
    if (!expect("vmo_create(a page)", ours::vmo_create(PAGE, ours::VmoOptions::None, &vmo),
                Status::Ok)) {
        return;
    }
    auto const after = value_of(CREATES);
    auto _ = ours::uandle_close(vmo);
    if (after.is_some() && *after <= *before) {
        fail("dispatcher.vmo.create did not move when this program made a VMO");
    }
}

/// Reading a counter's file takes system calls, so the count of them read a second time is above the
/// one read first.
auto check_syscalls_counted() -> void {
    constexpr auto CALLS = std::string_view{"/counters/syscall/calls"};
    auto const before = value_of(CALLS);
    auto const after = value_of(CALLS);
    if (before.is_none() || after.is_none()) {
        fail("syscall.calls does not read");
        return;
    }
    if (*after <= *before) {
        fail("syscall.calls did not move while this program read it");
    }
}

/// Nothing is writable or reachable but by its name: no write right, no name that is not the tree's,
/// nothing below a counter or a group file.
auto check_refusals() -> void {
    constexpr auto CREATE = std::string_view{"/counters/dispatcher/vmo/create"};
    expect("write to a counter", refused(CREATE, Flags::PermReadBytes | Flags::PermWriteBytes),
           Status::AccessDenied);
    expect("execute a counter", refused(CREATE, Flags::PermReadBytes | Flags::PermExecute),
           Status::AccessDenied);
    expect("a name that is not there", refused("/counters/dispatcher/nope", Flags::PermReadBytes),
           Status::NotFound);
    expect("the kernel's own spelling of a name",
           refused("/counters/dispatcher.vmo.create", Flags::PermReadBytes), Status::NotFound);
    expect("below a counter", refused("/counters/dispatcher/vmo/create/x", Flags::PermReadBytes),
           Status::NotDir);
    expect("a group file of a counter",
           refused("/counters/dispatcher/vmo/create/.group", Flags::PermReadBytes), Status::NotDir);
}

/// What the client library reads, which is what a program reads that asks for a counter by name or by
/// enumerator, a group, or the completions of a prefix.
auto check_client() -> void {
    constexpr counters::Client CLIENT;

    // Every enumerator the build generated from the kernel's sources is a counter of this kernel,
    // and reads: a name the kernel lost, or a spelling the directory does not serve, is found here.
    auto const enumerators = std::views::iota(u32{0}, counters::COUNTER_COUNT) |
                             std::views::transform([](u32 const number) {
                                 return static_cast<counters::Counter>(number);
                             });
    for (auto const counter: enumerators) {
        auto const value = CLIENT.value(counter);
        if (value.is_err()) {
            auto _ = ort::debug_line({"counters_checks: ", counters::info(counter).name, ": ",
                                      ours::to_string(value.unwrap_err())});
            fail("an enumerator does not read");
        }
    }

    // By name and by enumerator are the one counter; the VMOs the program made move it, so the
    // enumerator's read is not below the name's.
    auto const by_name = CLIENT.value("dispatcher.vmo.create");
    auto const by_enum = CLIENT.value(counters::Counter::DispatcherVmoCreate);
    if (by_name.is_err() || by_enum.is_err()) {
        fail("dispatcher.vmo.create by name or by enumerator does not read");
    } else if (by_enum.unwrap() < by_name.unwrap() || by_name.unwrap() <= 0) {
        fail("dispatcher.vmo.create by name and by enumerator disagree");
    }

    auto const missing = CLIENT.value("dispatcher.nope");
    expect("a name that is not there", status_of(missing), Status::NotFound);
    auto const group_as_counter = CLIENT.value("dispatcher.vmo");
    expect("a group's name read as a counter", status_of(group_as_counter), Status::NotFile);
    auto const empty_segment = CLIENT.value("dispatcher..vmo");
    expect("a name with an empty segment", status_of(empty_segment), Status::InvArgs);

    // A group is read whole: every counter below it, named from it.
    std::array<char, 8192> text{};
    auto const group = CLIENT.read_group("dispatcher.vmo", text);
    if (expect("read_group(dispatcher.vmo)", status_of(group), Status::Ok)) {
        constexpr auto WANTED = std::array<std::string_view, 2>{"create", "destroy"};
        auto names = group.unwrap().lines() | std::views::transform(&counters::GroupLine::name);
        if (!std::ranges::equal(names, WANTED)) {
            fail("read_group(dispatcher.vmo) is not create and destroy");
        }
    }
    auto const everything = CLIENT.read_group("", text);
    if (expect("read_group(\"\")", status_of(everything), Status::Ok)) {
        if (static_cast<usize>(std::ranges::distance(everything.unwrap().lines())) <
            counters::COUNTER_COUNT) {
            fail("read_group(\"\") lists fewer counters than the build knows of");
        }
    }
    std::array<char, 4> small{};
    expect("a group longer than the buffer", status_of(CLIENT.read_group("", small)),
           Status::BufferTooSmall);
    expect("a group that is not there", status_of(CLIENT.read_group("nope", text)),
           Status::NotFound);

    // The completions of a prefix are what its directory lists that begins the word.
    auto complete = [&](std::string_view const prefix, std::string_view const expected,
                        usize const count) {
        std::array<char, 1024> out{};
        auto const completions = CLIENT.complete(prefix, out);
        if (!expect("complete", status_of(completions), Status::Ok)) {
            return;
        }
        if (completions.unwrap().text() != expected || completions.unwrap().count() != count ||
            completions.unwrap().truncated()) {
            auto _ = ort::debug_line({"counters_checks: complete(", prefix, ")"});
            fail("the completions are not those the build's counters give");
        }
    };
    complete("dispatcher.vmo.c", "dispatcher.vmo.create\n", 1);
    complete("dispatcher.vmo.destroy", "dispatcher.vmo.destroy\n", 1);
    complete("sched", "schedule.\n", 1);
    complete("dispatcher.vmo.", "dispatcher.vmo.create\ndispatcher.vmo.destroy\n", 2);
    complete("dispatcher.vmo.x", "", 0);
    {
        std::array<char, 16> out{};
        expect("the completions of a group that is not there",
               status_of(CLIENT.complete("nope.x", out)), Status::NotFound);
    }
    {
        // Each group of the build is a completion of "", once.
        std::array<char, 2048> out{};
        auto const completions = CLIENT.complete("", out);
        if (!expect("complete(\"\")", status_of(completions), Status::Ok)) {
            return;
        }
        // The counters are in order, so those of one group are next to each other.
        auto group_of = [](counters::CounterInfo const &info) {
            return info.name.substr(0, info.name.find('.'));
        };
        auto const groups = static_cast<usize>(
            std::ranges::distance(counters::COUNTER_INFOS |
                                  std::views::chunk_by([&](auto const &before, auto const &after) {
                                      return group_of(before) == group_of(after);
                                  })));
        if (completions.unwrap().count() < groups) {
            fail("complete(\"\") lists fewer groups than the build's counters have");
        }
    }
}

} // namespace

auto main(int, char **) -> int {
    if (!expect("fsio::install()", fsio::install(), Status::Ok)) {
        auto _ = ort::debug_line("counters_checks: FAILED");
        return 1;
    }

    check_listing("/counters", "dispatcher", DirentType::Directory, "dispatcher.vmo.create");
    check_listing("/counters", ".group", DirentType::File, "nope");
    check_listing("/counters/dispatcher/vmo", "create", DirentType::File, "nope");
    check_listing("/counters/dispatcher/vmo", ".group", DirentType::File, "nope");

    constexpr auto VMO_LINES = std::array<std::string_view, 2>{"create", "destroy"};
    auto _ = check_group("/counters/dispatcher/vmo/.group", VMO_LINES, 2);
    constexpr auto ALL_LINES =
        std::array<std::string_view, 2>{"dispatcher.vmo.create", "schedule.steals"};
    auto const counters = check_group("/counters/.group", ALL_LINES, FEWEST_COUNTERS);
    check_live();
    check_syscalls_counted();
    check_refusals();
    check_client();

    if (FAILURES != 0) {
        char count[10];
        auto _ = ort::debug_line(
            {"counters_checks: ", ort::decimal(FAILURES, count), " check(s) FAILED"});
        return 1;
    }
    char count[10];
    auto _ = ort::debug_line({"counters_checks: passed (",
                              ort::decimal(static_cast<u32>(counters), count), " counters)"});
    return 0;
}
