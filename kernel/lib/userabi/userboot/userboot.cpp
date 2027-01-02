/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// userboot: the first program the kernel runs in ring 3, and the one that starts everything after
/// it.
///
/// The kernel always starts this program first (`kernel.select.userboot` picks which build of it,
/// and defaults to this one); what runs *next* is this program's decision, made from
/// `userboot.next=<name>` on the image's command line. An image that wants a different system says
/// so with `userboot.next`, not by putting another program in userboot's place.
///
/// It runs on the runtime like every other user program (//system/lib/runtime): _start reads the
/// processargs message the kernel queued on the bootstrap channel (make_bootstrap() in
/// //kernel/lib/userabi/src/userboot.cpp) and calls main(). That message carries the root job, the
/// boot image and, as environment strings, the image's user-space options (collect_user_options()
/// in //kernel/lib/userabi/src/userboot.cpp), the only way this program sees the command line. The
/// `userboot.*` ones are its own; the rest (`ours.autorun.boot`, which init reads) it hands on to
/// the next program as that program's environment.
///
/// It unpacks the BootFS from the boot image and starts the next program itself, with the
/// user-space launcher (launch::launch_from_bootfs(), U8): the BootFS mapped into its own address
/// space and made executable with vmex. The kernel loads this program and no other. The mapping and
/// the executable copy go with this process when it exits.

#include <limits>
#include <string_view>

#include <elfload/diagnostics.hpp>
#include <launch/bootfs.hpp>
#include <launch/launch.hpp>
#include <launch/plan.hpp>
#include <obi/container_view.hpp>
#include <obi/package_format.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ort/spin_hint.hpp>
#include <ort/startup.hpp>
#include <ours/object_info.hpp>
#include <ours/process_args.hpp>
#include <ours/resource.hpp>
#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>
#include <ustl/mem/align.hpp>
#include <ustl/option.hpp>
#include <ustl/result.hpp>

namespace {
/// The option naming the program to start next. Only the `key=value` form
/// means anything, since a bare `userboot.next` names no program;
/// ort::ProcessArgs::option() reads both as empty.
constexpr std::string_view NEXT_OPTION{"userboot.next"};

/// The family of options that are this program's own and stop here; every
/// other environment string is the next program's and is handed on.
constexpr std::string_view USERBOOT_OPTION_PREFIX{"userboot."};

/// The environment strings the next program gets: this program's own less
/// its `userboot.*` options.
///
/// Views into this process's processargs, which the runtime keeps for the
/// life of the process; held only until start_next() has copied them into
/// the next program's message.
///
/// Room for every option the kernel may relay (ours::MAX_USER_OPTIONS), so a
/// subset of them always fits.
struct HandedOn {
    std::string_view entries[ours::MAX_USER_OPTIONS];
    u32 count{0};
};

/// The handles the next program starts with besides its root region: what
/// the kernel handed this program, less the boot image, with the BootFS
/// unpacked from it in its place. Any but the job may be Invalid, and is then
/// left out.
struct HandedHandles {
    ours::Uandle job;
    ours::Uandle bootfs;
    ours::Uandle vmex;
    ours::Uandle vdso;
    ours::Uandle time_page;
    ours::Uandle clock_page;
    ours::Uandle debug;
    ours::Uandle sampling;
    ours::Uandle iommu;
    ours::Uandle irq;
    ours::Uandle ioport;
    ours::Uandle mmio;
    ours::Uandle acpi;
    ours::Uandle counters;
    ours::Uandle counter_names;
};

/// Prints "<what><status name>".
auto report(std::string_view const what, ours::Status const status) -> void {
    auto _ = ort::debug_line({what, std::string_view{ours::to_string(status)}});
}

auto to_str(std::string_view const text) -> std::string_view {
    return {text.data(), text.size()};
}

[[noreturn]]
auto halt() -> void {
    // The spin hint is load-bearing: C++'s forward-progress rule makes a loop with no side effects
    // undefined behaviour, and the compiler acts on that: at -O2 it deletes `for (;;) {}` and lets
    // control fall off the end of the function. ort::spin_hint() is a side effect the optimiser
    // must keep.
    //
    // Only the proof-of-life image comes here; every path that was asked to start something ends in
    // process_exit instead (see main). With nothing to hand on, staying keeps the timer interrupts
    // the kernel goes on taking from user space observable, as evidence that ring 3 resumed after
    // its last system call.
    for (;;) {
        ort::spin_hint();
    }
}

/// The environment strings that are not this program's own options. The kernel cannot filter them
/// for it: it sends one message, to this program, and has no say in what the next one gets. Nor is
/// everything handed on: what `userboot.next` was is none of init's business. One that does not
/// fit, which only happens if something other than the kernel wrote this program's message, is
/// dropped and named, as the kernel does with a token it has no room for.
auto collect_handed_on() -> HandedOn {
    HandedOn handed_on;
    for (auto const entry: ort::process_args().environ()) {
        if (entry.starts_with(USERBOOT_OPTION_PREFIX)) {
            continue;
        }
        if (handed_on.count == ours::MAX_USER_OPTIONS) {
            auto _ =
                ort::debug_line({"userboot: dropping ", to_str(entry), ": no room to hand it on"});
            continue;
        }
        handed_on.entries[handed_on.count++] = entry;
    }
    return handed_on;
}

/// The rights the BootFS is handed on with: no Write. Every program's code is mapped from slices of
/// this VMO, through an executable duplicate of it, so a holder that could write it could change
/// the code of every program started from it.
constexpr auto BOOTFS_RIGHTS =
    ours::Rights::Basic | ours::Rights::Read | ours::Rights::Map | ours::Rights::GetProperty;

/// |length| rounded up to whole pages, as a mapping is; OutOfRange if it
/// wraps or does not fit a usize.
auto mapping_size(u64 const length) -> ustl::Result<usize, ours::Status> {
    auto const rounded = ustl::round_up(length, launch::PAGE_SIZE);
    if (rounded < length || rounded > std::numeric_limits<usize>::max()) {
        return ustl::err(ours::Status::OutOfRange);
    }
    return ustl::ok(static_cast<usize>(rounded));
}

/// The user BootFS, unpacked from |image|, the boot image the kernel handed over (VmoBootdata),
/// into a VMO of its own: a read-only handle to it, or the step that failed, said on the console.
///
/// The image is mapped read-only and parsed as an OBI container; its StorageBootFs item is the
/// BootFS, LZ4-compressed. A VMO of the item's decompressed size is mapped read-write and the item
/// materialized into it (obi::ItemView::materialize(), which decompresses or copies). Then Write
/// goes: the handle handed back is a duplicate without it, and the writable one is closed.
///
/// The read-write mapping is taken down as soon as the BootFS is in it. Dropping Write from the
/// handle is not enough on its own: a writable mapping still writes the VMO, and the launcher in
/// every later program reads the BootFS in place, trusting that nobody can write it. The image's
/// read-only mapping stays until this process exits, which it does once the next program is
/// started.
auto unpack_bootfs(ours::Uandle const image, ours::Uandle const vma)
    -> ustl::Result<ours::Uandle, ours::Status> {
    using ours::Status;

    // The header through the VMO first: it alone says how long the image is.
    obi::ContainerHeader header{};
    if (auto const status = ours::vmo_read(image, &header, 0, sizeof(header));
        status != Status::Ok) {
        report("userboot: reading the boot image header = ", status);
        return ustl::err(status);
    }
    auto const image_size = mapping_size(header.container_size);
    if (image_size.is_err()) {
        report("userboot: sizing the boot image = ", image_size.unwrap_err());
        return ustl::err(image_size.unwrap_err());
    }
    ours::VirtAddr image_address{};
    if (auto const status = ours::vma_map(vma, ours::VmOptions::PermRead, 0, image, 0,
                                          image_size.unwrap(), &image_address);
        status != Status::Ok) {
        report("userboot: mapping the boot image = ", status);
        return ustl::err(status);
    }
    // ContainerView checks what the header claims against the bytes there.
    auto const container = obi::ContainerView::from(reinterpret_cast<u8 const *>(image_address),
                                                    static_cast<usize>(header.container_size));
    if (container.is_err()) {
        report("userboot: checking the boot image = ", container.unwrap_err());
        return ustl::err(container.unwrap_err());
    }

    // The first StorageBootFs item.
    auto found = ustl::Option<obi::ItemView>{ustl::NONE};
    for (usize index = 0; index < container.unwrap().item_count() && found.is_none(); ++index) {
        auto const candidate = container.unwrap().item(index);
        if (candidate.is_err()) {
            report("userboot: reading a boot image item = ", candidate.unwrap_err());
            return ustl::err(candidate.unwrap_err());
        }
        if (candidate.unwrap().type() == obi::ItemType::StorageBootFs) {
            found = ustl::Option<obi::ItemView>(candidate.unwrap());
        }
    }
    if (found.is_none() || found.value().format() != obi::ItemFormat::BootFs) {
        auto _ = ort::debug_line("userboot: the boot image has no BootFS item");
        return ustl::err(Status::NotFound);
    }
    auto const &item = found.value();

    auto const bootfs_size = mapping_size(item.memory_size());
    if (bootfs_size.is_err()) {
        report("userboot: sizing the BootFS = ", bootfs_size.unwrap_err());
        return ustl::err(bootfs_size.unwrap_err());
    }
    auto writable = ours::Uandle::Invalid;
    if (auto const status =
            ours::vmo_create(bootfs_size.unwrap(), ours::VmoOptions::None, &writable);
        status != Status::Ok) {
        report("userboot: creating the BootFS VMO = ", status);
        return ustl::err(status);
    }
    ours::VirtAddr bootfs_address{};
    auto status = ours::vma_map(vma, ours::VmOptions::PermRead | ours::VmOptions::PermWrite, 0,
                                writable, 0, bootfs_size.unwrap(), &bootfs_address);
    if (status != Status::Ok) {
        report("userboot: mapping the BootFS VMO = ", status);
    } else {
        if (auto const materialized =
                item.materialize({reinterpret_cast<u8 *>(bootfs_address), bootfs_size.unwrap()});
            materialized.is_err()) {
            status = materialized.unwrap_err();
            report("userboot: decompressing the BootFS = ", status);
        }
        // Done with whether or not it worked: the BootFS is read through its
        // VMO from here on, and never written again.
        if (auto const unmapped = ours::vma_unmap(vma, bootfs_address, bootfs_size.unwrap());
            unmapped != Status::Ok && status == Status::Ok) {
            status = unmapped;
            report("userboot: unmapping the writable BootFS = ", status);
        }
    }
    auto readonly = ours::Uandle::Invalid;
    if (status == Status::Ok) {
        status = ours::uandle_duplicate(writable, BOOTFS_RIGHTS, &readonly);
        if (status != Status::Ok) {
            report("userboot: dropping Write from the BootFS = ", status);
        }
    }
    auto _ = ours::uandle_close(writable);
    if (status != Status::Ok) {
        return ustl::err(status);
    }

    char size_text[18];
    auto _ = ort::debug_line({"userboot: unpacked the BootFS from the boot image, ",
                              ort::hex(item.memory_size(), size_text), " bytes"});
    return ustl::ok(readonly);
}

/// The launcher's failures, on the debug console: only the errors, each
/// naming the step.
auto print_launch_error(void *, elfload::Report const &report) -> void {
    if (report.severity != elfload::Severity::Error) {
        return;
    }
    std::string_view separator;
    std::string_view name;
    if (!report.name.empty()) {
        separator = ": ";
        name = {report.name.data(), report.name.size()};
    }
    auto _ = ort::debug_line(
        {"userboot: launch failed: ", {report.what.data(), report.what.size()}, separator, name});
}

/// Starts |name| from the BootFS with |launcher| under |handed|'s job, handing
/// it |handed| as its startup handles -- exactly what the kernel handed this
/// program, so the next program starts as it would have had the kernel
/// started it directly. argv is {|name|}; the environment is |environ|, the
/// options that were not this program's.
///
/// The process is started before its processargs are written, the reverse
/// of the kernel's order (make_bootstrap()): the job has to go into the
/// message, and channel_write takes every handle it sends out of this
/// process, so written first it would leave nothing to launch under. The
/// other way round costs nothing -- the runtime waits for READABLE before
/// it reads -- and saves a uandle_duplicate that would only leave userboot
/// holding a second root job handle it has no use for.
///
/// On success the handles have left this process. On failure to launch they
/// are still here, and the caller decides what to do with them; a failure
/// after the launch loses them with the message, and the new process,
/// finding PEER_CLOSED and no message, exits with ort::EXIT_START_FAILED.
auto start_next(launch::BootfsLauncher const &launcher, HandedHandles const &handed,
                std::string_view const name, HandedOn const &environ) -> ours::Status {
    using ours::Status;

    // The child's root VMA and its handle to itself first, filled in once the launcher has made the
    // child and handed both back; their uandle_info is known already, so the message can be encoded
    // before. Room for them and every handle |handed| holds.
    constexpr u32 MAX_HANDLES = 20;
    ours::Uandle handles[MAX_HANDLES] = {ours::Uandle::Invalid, ours::Uandle::Invalid, handed.job};
    u32 infos[MAX_HANDLES] = {ours::uandle_info(ours::HandleType::VmaRoot, 0),
                              ours::uandle_info(ours::HandleType::ProcSelf, 0),
                              ours::uandle_info(ours::HandleType::JobDefault, 0)};
    u32 count = 3;
    auto const add = [&](ours::Uandle const handle, u32 const info) {
        if (handle != ours::Uandle::Invalid && count < MAX_HANDLES) {
            handles[count] = handle;
            infos[count++] = info;
        }
    };
    add(handed.bootfs, ours::uandle_info(ours::HandleType::VmoBootfs, 0));
    // The vDSO's VMO: the next program starts processes too, and maps the
    // vDSO into them (K23).
    add(handed.vdso, ours::uandle_info(ours::HandleType::VmoVdso, 0));
    // The shared vDSO time page and optional companion MMIO counter page.
    add(handed.time_page, ours::uandle_info(ours::HandleType::VmoTimePage, 0));
    add(handed.clock_page, ours::uandle_info(ours::HandleType::VmoClockPage, 0));
    // Handed on after this program's own use of it, the BootFS's executable
    // copy: the next program makes its own (design D3).
    add(handed.vmex,
        ours::uandle_info(ours::HandleType::SystemResource, u16(ours::RSRC_SYSTEM_VMEX_BASE)));
    add(handed.debug,
        ours::uandle_info(ours::HandleType::SystemResource, u16(ours::RSRC_SYSTEM_DEBUG_BASE)));
    add(handed.sampling,
        ours::uandle_info(ours::HandleType::SystemResource, u16(ours::RSRC_SYSTEM_SAMPLING_BASE)));
    add(handed.iommu,
        ours::uandle_info(ours::HandleType::SystemResource, u16(ours::RSRC_SYSTEM_IOMMU_BASE)));
    // The roots of the interrupt lines, the I/O ports and the physical address
    // space, which this program has no use for: the next decides which driver
    // gets which line, port and range.
    add(handed.irq, ours::uandle_info(ours::HandleType::IrqResource, 0));
    add(handed.ioport, ours::uandle_info(ours::HandleType::IoportResource, 0));
    add(handed.mmio, ours::uandle_info(ours::HandleType::MmioResource, 0));
    // The ACPI tables, read only, which this program has no use for: the next
    // serves them on as ours.boot.Acpi. Absent on a platform that read none.
    add(handed.acpi, ours::uandle_info(ours::HandleType::VmoAcpi, 0));
    // The kernel's counters and what names them, read only, which this program has no use for:
    // the next holds them and serves them on once the manifests route them.
    add(handed.counters, ours::uandle_info(ours::HandleType::VmoCounters, 0));
    add(handed.counter_names, ours::uandle_info(ours::HandleType::VmoCounterNames, 0));

    // The header, as many handle_infos as |infos| holds, a name of at most
    // 63 bytes and its NUL -- the kernel keeps program names in 64 -- and the
    // environment, a subset of what the kernel relayed and so within
    // USER_OPTIONS_BYTES: the same sum the kernel sizes this program's own
    // message by (make_bootstrap()), so encoding cannot fail for want of
    // room.
    constexpr usize MESSAGE_BYTES =
        sizeof(ours::ProcArgs) + sizeof(infos) + 64 + ours::USER_OPTIONS_BYTES;
    u8 message[MESSAGE_BYTES];
    u32 length = 0;
    std::string_view const args[] = {name};
    if (auto const status = ours::encode_process_args(
            message, {infos, count}, args, {environ.entries, environ.count}, {}, &length);
        status != Status::Ok) {
        return status;
    }

    ours::Uandle here = ours::Uandle::Invalid;
    ours::Uandle there = ours::Uandle::Invalid;
    if (auto const status = ours::channel_create(ours::ChannelCreateOptions::None, &here, &there);
        status != Status::Ok) {
        return status;
    }
    // |there| leaves this process whatever the launch answers.
    auto const started = launch::launch_from_bootfs(
        launcher, handed.job, name, there, {.report = print_launch_error, .context = nullptr});
    if (started.is_err()) {
        auto _ = ours::uandle_close(here);
        return started.unwrap_err();
    }
    handles[0] = started.unwrap().root_vma;
    // userboot does not wait for the next program: it exits once the message
    // is written. So the process handle goes to the child itself, as its
    // ProcSelf, with every right process_create gave it: nothing here needs
    // a copy.
    handles[1] = started.unwrap().process;
    auto const written =
        ours::channel_write(here, ours::ChannelWriteOptions::None, message, length, handles, count);
    auto _ = ours::uandle_close(here);
    return written;
}
} // namespace

/// Says so when the kernel handed over a crash record from the previous boot
/// (HandleType::VmoCrashlog): a read-only VMO holding the record's text, the panic's message on its
/// first line. userboot only reports that line and lets the VMO go.
auto report_crashlog() -> void {
    auto const crashlog = ort::take_startup_handle(ours::HandleType::VmoCrashlog, 0);
    if (crashlog == ours::Uandle::Invalid) {
        return;
    }
    // The VMO is whole pages, so this much can always be read; past the
    // record's end it is zeros.
    char first[160] = {};
    if (ours::vmo_read(crashlog, first, 0, sizeof(first)) == ours::Status::Ok) {
        auto line = std::string_view(first, sizeof(first));
        line = line.substr(0, line.find_first_of(std::string_view("\n\0", 2)));
        auto _ = ort::debug_line({"userboot: the previous boot's crash record: ", line});
    }
    auto _ = ours::uandle_close(crashlog);
}

auto main(int, char **) -> int {
    // The kernel hands this program its handle to itself, as every starter
    // does; the runtime keeps it. Checked here, the one program the kernel
    // starts, since nothing after it sees how the kernel started it.
    ours::InfoProcess self{};
    if (auto const status = ours::object_get_info(ort::process_self(), ours::InfoTopic::Process,
                                                  &self, sizeof(self), nullptr, nullptr);
        status != ours::Status::Ok) {
        report("userboot: object_get_info(process_self()) FAILED: ", status);
    }

    auto const next = ort::process_args().option(NEXT_OPTION);
    {
        // In ring 3, with processargs already read. The line is the proof
        // this program ran: the kernel built a process and mapped this ELF
        // and the vDSO. A named next program starts after it; with none,
        // the process halts on the line.
        auto _ = ort::debug_line("userboot: hello from ring 3");
    }
    if (next.empty()) {
        halt();
    }

    // From here on every path returns, and the runtime turns main's value
    // into process_exit: userboot's work is done once the next program has
    // what it needs, and a userboot that cannot give it that has nothing
    // else to do either, so success and failure end the same way. Its exit
    // takes nothing with it: the next program lives under the root job, not
    // under userboot, and holds the only handles userboot had.
    auto const job = ort::take_startup_handle(ours::HandleType::JobDefault, 0);
    if (job == ours::Uandle::Invalid) {
        auto _ = ort::debug_line("userboot: started without the root job");
        return 1;
    }
    auto const image = ort::take_startup_handle(ours::HandleType::VmoBootdata, 0);
    auto const vmex = ort::take_startup_handle(ours::HandleType::SystemResource,
                                               u16(ours::RSRC_SYSTEM_VMEX_BASE));
    auto const debug = ort::take_startup_handle(ours::HandleType::SystemResource,
                                                u16(ours::RSRC_SYSTEM_DEBUG_BASE));
    auto const sampling = ort::take_startup_handle(ours::HandleType::SystemResource,
                                                   u16(ours::RSRC_SYSTEM_SAMPLING_BASE));
    auto const iommu = ort::take_startup_handle(ours::HandleType::SystemResource,
                                                u16(ours::RSRC_SYSTEM_IOMMU_BASE));
    auto const irq = ort::take_startup_handle(ours::HandleType::IrqResource, 0);
    auto const ioport = ort::take_startup_handle(ours::HandleType::IoportResource, 0);
    auto const mmio = ort::take_startup_handle(ours::HandleType::MmioResource, 0);
    auto const acpi = ort::take_startup_handle(ours::HandleType::VmoAcpi, 0);
    auto const counters = ort::take_startup_handle(ours::HandleType::VmoCounters, 0);
    auto const counter_names = ort::take_startup_handle(ours::HandleType::VmoCounterNames, 0);
    auto const vdso = ort::take_startup_handle(ours::HandleType::VmoVdso, 0);
    auto const time_page = ort::take_startup_handle(ours::HandleType::VmoTimePage, 0);
    auto const clock_page = ort::take_startup_handle(ours::HandleType::VmoClockPage, 0);
    auto const vma = ort::take_startup_handle(ours::HandleType::VmaRoot, 0);
    report_crashlog();

    // The kernel mints sampling and the two roots on every boot, so the
    // absence of one is the kernel's mistake and worth a line. It is not
    // worth the boot: nothing needs the profiler or a driver's resources to
    // start the next program.
    if (sampling == ours::Uandle::Invalid) {
        auto _ = ort::debug_line("userboot: started without the sampling resource");
    }
    if (iommu == ours::Uandle::Invalid) {
        auto _ = ort::debug_line("userboot: started without the IOMMU resource");
    }
    if (irq == ours::Uandle::Invalid || ioport == ours::Uandle::Invalid) {
        auto _ = ort::debug_line("userboot: started without the IRQ or I/O port resource");
    }
    if (mmio == ours::Uandle::Invalid) {
        auto _ = ort::debug_line("userboot: started without the MMIO resource");
    }

    // Without the boot image there is no BootFS, and without the BootFS
    // nothing to start the next program from: the kernel loads no program
    // but this one.
    if (image == ours::Uandle::Invalid || vmex == ours::Uandle::Invalid ||
        vdso == ours::Uandle::Invalid || vma == ours::Uandle::Invalid) {
        auto _ = ort::debug_line({"userboot: cannot start ", to_str(next),
                                  " (missing the boot image, vmex, vDSO or VmaRoot)"});
        return 1;
    }
    auto const unpacked = unpack_bootfs(image, vma);
    // Read once; the BootFS is the next program's, the rest of the image
    // nobody's.
    auto _ = ours::uandle_close(image);
    if (unpacked.is_err()) {
        return 1;
    }
    auto const bootfs = unpacked.unwrap();
    auto const made = launch::make_bootfs_launcher(
        bootfs, vmex, vdso, vma, {.report = print_launch_error, .context = nullptr});
    if (made.is_err()) {
        report("userboot: setting the launcher up = ", made.unwrap_err());
        return 1;
    }
    auto launcher = made.unwrap();
    launcher.time_page = time_page;
    launcher.clock_page = clock_page;

    auto _ = ort::debug_line({"userboot: starting ", to_str(next)});
    auto const handed_on = collect_handed_on();
    for (auto index = u32(0); index < handed_on.count; ++index) {
        auto _ = ort::debug_line(
            {"userboot: passing ", to_str(handed_on.entries[index]), " to ", to_str(next)});
    }
    auto const handed = HandedHandles{
        .job = job,
        .bootfs = bootfs,
        .vmex = vmex,
        .vdso = vdso,
        .time_page = time_page,
        .clock_page = clock_page,
        .debug = debug,
        .sampling = sampling,
        .iommu = iommu,
        .irq = irq,
        .ioport = ioport,
        .mmio = mmio,
        .acpi = acpi,
        .counters = counters,
        .counter_names = counter_names,
    };
    auto const status = start_next(launcher, handed, next, handed_on);
    // The executable copy was only for the launch; the next program makes
    // its own from the BootFS handed on.
    auto _ = ours::uandle_close(launcher.executable);
    if (status != ours::Status::Ok) {
        report("userboot: starting the next program = ", status);
        return 1;
    }
    auto _ = ort::debug_line({"userboot: started ", to_str(next)});
    return 0;
}
