/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// The kernel side of userboot: find the first user program, build a process
/// around it, hand it what it starts with, and enter it.
#include <userabi/userboot.hpp>

#include <algorithm>
#include <string_view>

#include <cstring>

#include "resource.hpp"
#include <acpi/table_export.hpp>
#include <counter_export/counter_export.hpp>
#include <elfload/binder.hpp>
#include <elfload/program.hpp>
#include <gktl/counter.hpp>
#include <heap/new.hpp>
#include <kelfload/loader.hpp>
#include <logz4/log.hpp>
#include <ours/assert.hpp>
#include <ours/boot/handoff.hpp>
#include <ours/boot/options.hpp>
#include <ours/mm/physmap.hpp>
#include <ours/mm/pmm.hpp>
#include <ours/object/channel_dispatcher.hpp>
#include <ours/object/clock.hpp>
#include <ours/object/handle.hpp>
#include <ours/object/handle_table.hpp>
#include <ours/object/job_dispatcher.hpp>
#include <ours/object/message_packet.hpp>
#include <ours/object/process_dispatcher.hpp>
#include <ours/object/thread_dispatcher.hpp>
#include <ours/object/vma_dispatcher.hpp>
#include <ours/object/vmo_dispatcher.hpp>
#include <ours/platform/acpi.hpp>
#include <ours/process_args.hpp>
#include <ours/status.hpp>
#include <ours/vdso_time_page.hpp>
#include <ours/vma.hpp>
#include <ustl/mem/align.hpp>
#include <ustl/option.hpp>

namespace userabi {
using namespace ours;

namespace {
    /// The vDSO's name in the same BootFS, installed by
    /// //kernel/lib/userabi/vdso with the same has_patches = false convention.
    constexpr std::string_view VDSO_FILE{"vdso"};

    /// Name, st_value and size of each published record, generated from the
    /// unstripped vDSO and packaged beside it. The stripped file has no
    /// symbol table.
    constexpr std::string_view VDSO_PUBLISHED{"vdso.published"};

    /// elfload's reports as lines in the kernel log. A Note, which says where an import was bound,
    /// goes out at info.
    auto log_elfload(void *, elfload::Report const &report) -> void {
        u64 value = 0;
        if (report.value.is_some()) {
            value = report.value.value();
        }
        if (report.severity == elfload::Severity::Note) {
            log::info("elfload: {} '{}' to {:X}", report.what, report.name, value);
            return;
        }
        if (!report.name.empty() && report.value.is_some()) {
            log::error("elfload: {}: {} at {:#x}", report.what, report.name, value);
        } else if (!report.name.empty()) {
            log::error("elfload: {}: {}", report.what, report.name);
        } else if (report.value.is_some()) {
            log::error("elfload: {}: {:#x}", report.what, value);
        } else {
            log::error("elfload: {}", report.what);
        }
    }

    constexpr elfload::Diagnostics ELFLOAD_LOG{.report = log_elfload, .context = nullptr};

    /// A program name, kept as a NUL-terminated buffer rather than as a view.
    ///
    /// launch() is handed a view, from the boot options, while
    /// ProcessDispatcher and the loader below both want a C string; copying
    /// once here is cheaper than having each caller find that out. The
    /// capacity is the one boot::BootOptions gives `kernel.select.userboot`,
    /// so any name the command line can select also fits here.
    struct ProgramName {
        char text[64]{};

        [[nodiscard]]
        auto view() const -> std::string_view {
            return {text};
        }
    };

    /// What loading produced: the mapped image, and the top of the stack mapped beside it.
    struct LoadedImage {
        elfload::Image image;
        VirtAddr stack_top{};
    };

    /// Where a program's stack goes, and how big. Placed a long way above the image rather than
    /// immediately after it, so that a stack overflow runs into unmapped address space and faults
    /// instead of quietly chewing through .bss: nothing is mapped below it, so that address space
    /// is the guard. 64 KiB is room for a program that keeps a 2 KiB registry buffer and calls
    /// through several layers. The address is fixed because there is no ASLR; every process has its
    /// own address space, so two programs do not collide there.
    constexpr VirtAddr USER_STACK_TOP = PROCESS_ASPACE_BASE + 16_mb;
    constexpr usize USER_STACK_SIZE = 64_kb;

    /// The stack pointer a program starts with, given the top of its stack: aligned down to 16 and
    /// then 8 lower. The SysV ABI promises every function that at its entry %rsp + 8 is 16-byte
    /// aligned, since the call that got there pushed an 8-byte return address onto an aligned
    /// stack. `_start` is compiled on that promise, but nothing calls it: the kernel iretq's
    /// straight to it, so the entry sp is made to look as a call would leave it.
    [[nodiscard]]
    constexpr auto initial_stack_pointer(VirtAddr const top) -> VirtAddr {
        return VirtAddr{std::to_underlying(top) & ~15_usize} - 8;
    }
    static_assert(std::to_underlying(initial_stack_pointer(USER_STACK_TOP)) % 16 == 8);

    /// The vDSO, laid out in one VMO once and mapped into every process: into userboot by launch(),
    /// and into every other by a user-space launcher, through the handle userboot is given
    /// (VmoVdso) and hands on. Written once by lay_out_vdso(), before any user thread exists. The
    /// anchor page in its read-only data is written after that, through this VMO; the mappings stay
    /// read-only.
    struct SharedVdso {
        kelfload::ImageVmo image;

        /// The vDSO's file in the kernel package, which the Binder reads the
        /// vDSO's exports from when launch() binds userboot.
        ustl::views::Span<u8 const> file;

        /// Laid out yet: the VMO handle is empty until lay_out_vdso() runs.
        /// Not a ustl::Option, whose move has to be noexcept, which
        /// KernelHandle's is not.
        [[nodiscard]]
        auto ready() const -> bool {
            return static_cast<bool>(image.vmo.dispatcher());
        }
    };
    SharedVdso SHARED_VDSO;

    /// Read-only time VMOs exported by `kernel/object::create_vdso_time_vmos()`:
    /// - `TIME_PAGE_VMO`: always present, holds `ours::VdsoTimePage` (RAM page).
    /// - `MMIO_COUNTER_VMO`: optional companion MMIO counter VMO, present only when
    ///   `ClockReadMode::Mmio64` is used.
    object::KernelHandle<object::VmoDispatcher> TIME_PAGE_VMO;
    object::KernelHandle<object::VmoDispatcher> MMIO_COUNTER_VMO;

    /// Read, map, duplicate, transfer, inspect. No Write: ring 3 only reads time pages.
    constexpr auto TIME_PAGE_RIGHTS =
        Rights::Read | Rights::Map | Rights::Duplicate | Rights::Transfer | Rights::Inspect;

    /// The previous boot's crash record, copied into a VMO by stash_crashlog()
    /// for write_bootstrap(), or empty. Written and read on the laborer
    /// thread only -- the Platform init hook, then userboot_init() -- so plain
    /// is enough.
    object::KernelHandle<object::VmoDispatcher> CRASHLOG_VMO;
    Rights CRASHLOG_VMO_RIGHTS;

    /// What userboot may do with the crash record: read it and map it, never
    /// change it -- it is the kernel's account of the last boot.
    constexpr auto CRASHLOG_RIGHTS = Rights::Basic | Rights::Read | Rights::Map;

    /// The command-line options that belong to user space rather than to the kernel: `userboot.*`,
    /// the userboot program's own (`userboot.next`, the program it starts next, first among them),
    /// and `ours.autorun.*`, which init reads (`ours.autorun.boot`, a program to start once the
    /// shell is up). The kernel parses neither family; it only decides that they cross.
    ///
    /// The table is an allow list: the kernel's own options (`kernel.shell`, `kernel.name`, ...)
    /// steer ring 0 and stay there, so a new kernel option does not leak out by default. A new
    /// user-space option family is one more row here. The kernel forwards the tokens rather than
    /// handing the boot container on for user space to parse, and the userboot program passes on
    /// what is not its own.
    constexpr std::string_view USER_OPTION_PREFIXES[] = {
        "userboot.",
        "ours.autorun.",
    };

    /// The user-space tokens of the image's command line, in order.
    ///
    /// At most MAX_USER_OPTIONS of them, USER_OPTIONS_BYTES in all
    /// (<ours/process_args.hpp>): the message is built in a fixed buffer on
    /// this thread's stack (write_bootstrap()), and the programs that pass
    /// the options on size theirs from the same bound.
    ///
    /// Views into the boot image's Config item. They are valid only while the
    /// kernel holds the image: make_boot_image_handle() gives the image's
    /// frames to userboot's VMO, and they go back to the page allocator when
    /// userboot closes it. So they are held only until write_bootstrap() has
    /// copied them into the message, which it does before it takes the image.
    struct UserOptions {
        std::string_view tokens[MAX_USER_OPTIONS];
        u32 count{0};
    };

    /// Whether |token| belongs to one of the USER_OPTION_PREFIXES families.
    auto is_user_option(std::string_view const token) -> bool {
        for (auto const prefix: USER_OPTION_PREFIXES) {
            if (token.starts_with(prefix)) {
                return true;
            }
        }
        return false;
    }

    /// Picks the user-space tokens out of the image's command line.
    ///
    /// Not a boot::BootOptions entry: nothing here is parsed. The kernel neither knows which
    /// user-space keys exist nor what their values mean, so it relays whole tokens. A token that
    /// does not fit is dropped and named, not truncated, and the rest are still forwarded: a
    /// truncated `userboot.next=` would start a program nobody asked for, while a dropped one
    /// leaves userboot on its defaults with the reason in the log.
    auto collect_user_options() -> UserOptions {
        UserOptions options;
        auto const package = boot::boot_package();
        if (package.is_err()) {
            return options;
        }
        auto const cmdline = package.unwrap().command_line();
        if (cmdline.is_none()) {
            return options;
        }

        usize bytes = 0;
        cmdline.value().for_each_token([&options, &bytes](std::string_view const token) -> void {
            if (!is_user_option(token)) {
                return;
            }
            if (options.count == MAX_USER_OPTIONS ||
                bytes + token.size() + 1 > USER_OPTIONS_BYTES) {
                log::error("userabi: dropping {}: no room for it in the first process's "
                           "processargs",
                           token);
                return;
            }
            options.tokens[options.count++] = token;
            bytes += token.size() + 1;
        });
        return options;
    }

    /// The rights userboot's handle to the boot image carries: enough to read
    /// it and map it, and nothing to change it with.
    constexpr auto BOOT_IMAGE_RIGHTS = Rights::Basic | Rights::Read | Rights::Map;

    /// What a handle to the ACPI tables' VMO gives: to read, to map, to
    /// duplicate and to pass on, and not to write, so that every holder sees
    /// the tables as the kernel laid them out.
    constexpr auto ACPI_TABLES_RIGHTS = Rights::Basic | Rights::Read | Rights::Map;

    /// The most bytes of tables handed over. A machine's tables are tens of
    /// kilobytes; this refuses a firmware that lists something absurd, not one
    /// that is merely large.
    constexpr usize ACPI_TABLES_MAX_BYTES = 8 * 1024 * 1024;

    /// What a handle to either counter VMO gives: to read, to map, to duplicate and to pass on, and
    /// not to write, so that no holder can change what another reads.
    constexpr auto COUNTERS_RIGHTS = Rights::Basic | Rights::Read | Rights::Map;

    /// A handle to |made|, one of the two VMOs counter_export builds, with what COUNTERS_RIGHTS
    /// allows and no more; empty, said why, when |made| is not a VMO or no handle can be made.
    template <typename Vmo>
    auto counter_handle(ustl::Result<ustl::Arc<Vmo>, Status> const &made,
                        std::string_view const what) -> ustl::Box<object::Handle> {
        if (made.is_err()) {
            log::warn("userabi: not handing the counters over, no VMO for {}: {}", what,
                      to_string(made.unwrap_err()));
            return {};
        }
        object::KernelHandle<object::VmoDispatcher> vmo;
        auto rights = Rights::None;
        if (auto const status = object::VmoDispatcher::create(made.unwrap(), vmo, rights);
            Status::Ok != status) {
            log::warn("userabi: not handing the counters over, no dispatcher for {}: {}", what,
                      to_string(status));
            return {};
        }
        return object::Handle::make(std::move(vmo), rights & COUNTERS_RIGHTS);
    }

    /// The two VMOs a program that reports the kernel's counters needs: the counts of every CPU
    /// and the descriptors that name them (<ours/counters.hpp>). Both or neither, since a count
    /// without its name means nothing: |counts| and |names| are left empty, said why, when either
    /// cannot be made, and the machine still boots.
    auto make_counter_handles(ustl::Box<object::Handle> &counts, ustl::Box<object::Handle> &names)
        -> void {
        auto counts_handle = counter_handle(counter_export::make_counts(), "the counts");
        auto names_handle = counter_handle(counter_export::make_names(), "their names");
        if (!counts_handle || !names_handle) {
            return;
        }
        log::info("userabi: {} counters on {} CPUs, handed to userboot", gktl::Counter::count(),
                  MAX_CPU);
        counts = std::move(counts_handle);
        names = std::move(names_handle);
    }

    /// The boot image, the whole OBI container phys handed over, as a VMO for userboot
    /// (VmoBootdata). userboot finds the user BootFS in it, a StorageBootFs item, and unpacks it
    /// itself, so the kernel never reads that item. The whole image rather than the one item: it
    /// describes itself, with each item's compression and decompressed size in its descriptor, and
    /// cutting an item out would mean parsing it here.
    ///
    /// Not a copy: the VMO takes the image's own frames (VmoDispatcher::create_from_wired_pages()),
    /// and they go to the page allocator when userboot closes it. A paged VMO, not a physical one:
    /// a physical VMO would never free the frames, and vmo_read cannot read one.
    ///
    /// The image is taken here (boot::take_boot_image()): after this the kernel reads nothing of
    /// it, and a late reader panics, so this runs last of everything that reads the image, in
    /// write_bootstrap(). An empty Box, said why, if the VMO cannot be made.
    auto make_boot_image_handle() -> ustl::Box<object::Handle> {
        auto const image = boot::take_boot_image();
        auto *const base = mm::PhysMap::phys_to_virt<u8>(image.base);
        if (base == nullptr) {
            log::error("userabi: the boot image is outside the physmap");
            return {};
        }

        // The slack after the image's last byte, in the frame phys reserved whole
        // (BootPackageInput::reserve()): userboot would see it, so it is zeroed. Here and not in
        // phys, because the RSDP pointer points into the unreserved Multiboot info block, which may
        // share that frame, and ACPI read it long ago: its init hook runs at
        // InitLevel::Acpi, in init_platform_early(), before the page allocator starts,
        // and keeps no pointer to it.
        auto const size = ustl::round_up(image.size, PAGE_SIZE);
        std::memset(base + image.size, 0, size - image.size);

        object::KernelHandle<object::VmoDispatcher> vmo;
        Rights rights;
        if (auto const status =
                object::VmoDispatcher::create_from_wired_pages(image.base, size, vmo, rights);
            Status::Ok != status) {
            log::error("userabi: could not give the boot image's frames to a VMO: {}",
                       to_string(status));
            return {};
        }
        log::info("userabi: {} frames of the boot image handed to userboot, not copied",
                  size / PAGE_SIZE);
        auto handle = object::Handle::make(std::move(vmo), rights & BOOT_IMAGE_RIGHTS);
        if (!handle) {
            log::error("userabi: could not make a handle to the boot image");
        }
        return handle;
    }

    /// The machine's ACPI tables as a read-only VMO, laid out by
    /// acpi::export_tables() in the format of <ours/acpi_tables.hpp>, for the
    /// route service that reads AML to start from.
    ///
    /// A copy, made here and not at the platform's init: the tables are read
    /// in place then, before the page allocator exists, and a VMO needs it.
    /// The firmware's pages stay where they are and are never mapped into a
    /// process, so nothing needs the MmIo root to read them.
    ///
    /// An empty Box, said why, when the platform read no ACPI tables or the
    /// VMO cannot be made: a machine without them still boots.
    auto make_acpi_tables_handle() -> ustl::Box<object::Handle> {
        auto *const tables = get_acpi_tables();
        if (tables == nullptr) {
            log::info("userabi: no ACPI tables to hand to user space");
            return {};
        }

        auto const layout = acpi::plan_export(*tables);
        if (layout.count == 0 || layout.size > ACPI_TABLES_MAX_BYTES) {
            log::warn("userabi: not handing the ACPI tables over: {} tables, {} bytes",
                      layout.count, layout.size);
            return {};
        }
        auto bytes = ktl::Vec<u8>{};
        if (bytes.try_resize(layout.size).is_err()) {
            log::warn("userabi: no memory to lay out the ACPI tables ({} bytes)", layout.size);
            return {};
        }
        auto const used = acpi::export_tables(*tables, {bytes.data(), bytes.size()});
        if (!used) {
            log::warn("userabi: could not lay out the ACPI tables: {}", to_string(used.error()));
            return {};
        }

        object::KernelHandle<object::VmoDispatcher> vmo;
        Rights rights;
        if (auto const status = object::VmoDispatcher::create_resident(
                ustl::round_up(used.unwrap(), PAGE_SIZE), vmo, rights);
            Status::Ok != status) {
            log::warn("userabi: no VMO for the ACPI tables: {}", to_string(status));
            return {};
        }
        if (auto const status = vmo.dispatcher()->write(bytes.data(), 0, used.unwrap());
            Status::Ok != status) {
            log::warn("userabi: could not copy the ACPI tables: {}", to_string(status));
            return {};
        }

        log::info("userabi: {} ACPI tables, {} bytes, handed to userboot; DSDT {}, {} left out",
                  layout.count, used.unwrap(), layout.has_dsdt ? "found" : "not found",
                  layout.skipped);
        auto handle = object::Handle::make(std::move(vmo), rights & ACPI_TABLES_RIGHTS);
        if (!handle) {
            log::error("userabi: could not make a handle to the ACPI tables");
        }
        return handle;
    }

    /// The first process's bootstrap channel. The end returned is the one the
    /// process gets in %rdi; |kernel_end| stays here, to write the processargs
    /// on once the process exists (write_bootstrap()), because one of the
    /// handles in it -- the root VMA -- only exists from then on.
    auto make_bootstrap_channel(object::KernelHandle<object::ChannelDispatcher> &kernel_end)
        -> ustl::Box<object::Handle> {
        object::KernelHandle<object::ChannelDispatcher> user_end;
        Rights channel_rights;
        if (auto const status =
                object::ChannelDispatcher::create(&kernel_end, &user_end, &channel_rights);
            Status::Ok != status) {
            log::error("userabi: could not make the bootstrap channel: {}", to_string(status));
            return {};
        }
        return object::Handle::make(std::move(user_end), channel_rights);
    }

    /// The first process's processargs message (design 3.3), written on
    /// |kernel_end| after the process was launched: the order a launcher
    /// keeps.
    ///
    /// The message carries argv = {|program|}, the environment
    /// collect_user_options() finds -- the image's user-space options, which
    /// is how the userboot program learns `userboot.next` and init, through
    /// it, `ours.autorun.boot` -- and the startup handles:
    ///
    ///   JobDefault  the root job, with its default rights -- what processes
    ///               are created under, so the first process is the one that
    ///               can start the rest of the system;
    ///   VmaRoot     |root_vma|, the process's own root region, which launch()
    ///               handed back;
    ///   ProcSelf    |process|, its handle to itself, also from launch();
    ///   VmoVdso     the vDSO's VMO, to map it into the processes this one is
    ///               to start;
    ///   VmoTimePage
    ///               the shared read-only `VdsoTimePage` RAM VMO, mapped into
    ///               every process so the vDSO can read the active time anchor
    ///               and dispatch on `ClockReadMode`;
    ///   VmoClockPage
    ///               the optional companion MMIO counter page, present only
    ///               when the active clock source uses `ClockReadMode::Mmio64`;
    ///   SystemResource
    ///               one per System slot minted here, the slot in the
    ///               uandle_info's argument: VMEX, SAMPLING and IOMMU always, DEBUG
    ///               when the boot options ask for debug input;
    ///   IrqResource, IoportResource, MmioResource
    ///               the roots of the three ranged kinds a driver needs, every
    ///               interrupt line, every I/O port and the physical address
    ///               space;
    ///   VmoBootdata the boot image (make_boot_image_handle()), which userboot
    ///               unpacks the user BootFS from. The kernel gives it no
    ///               BootFS: it neither builds nor reads the user's.
    ///   VmoCrashlog the crash record the previous boot's panic left
    ///               (stash_crashlog()), read only, and only when there was
    ///               one;
    ///   VmoAcpi     the ACPI tables (make_acpi_tables_handle()), read only,
    ///               and only on a platform that read them;
    ///   VmoCounters, VmoCounterNames
    ///               the kernel's measurement counters and what names them
    ///               (make_counter_handles()), read only, together.
    ///
    /// Everything is made on this kernel thread, which belongs to no process,
    /// so none of these handles is charged to anyone's quota
    /// (object::Handle::make() charges the current process, and there is
    /// none).
    ///
    /// The caller drops the kernel's end after this, as a KernelHandle, whose
    /// destructor tells the channel its last holder is gone. Its message
    /// stays queued and readable; the process sees PEER_CLOSED alongside it,
    /// which the runtime is ready for (it waits for READABLE or PEER_CLOSED,
    /// then reads).
    ///
    /// Says why on any failure.
    auto write_bootstrap(object::ChannelDispatcher &kernel_end, std::string_view const program,
                         ustl::Box<object::Handle> root_vma, ustl::Box<object::Handle> process)
        -> Status {
        // Only handles that exist go in, and each info beside its handle in the same position:
        // MessagePacket takes the kernel's word that none is empty.
        constexpr u32 MAX_BOOTSTRAP_HANDLES = 20;
        ustl::Box<object::Handle> handles[MAX_BOOTSTRAP_HANDLES];
        u32 infos[MAX_BOOTSTRAP_HANDLES] = {};
        u32 count = 0;
        auto const push_handle = [&](ustl::Box<object::Handle> handle, u32 const info) -> void {
            DEBUG_ASSERT(count < MAX_BOOTSTRAP_HANDLES, "bootstrap handle table overflow");
            handles[count] = std::move(handle);
            infos[count++] = info;
        };
        push_handle(std::move(root_vma), uandle_info(HandleType::VmaRoot, 0));
        // Its handle to itself, which every starter hands over and the
        // runtime keeps (ort::process_self()).
        push_handle(std::move(process), uandle_info(HandleType::ProcSelf, 0));
        auto root_job_handle = object::Handle::make_from_existing(
            object::JobDispatcher::root_job(), object::JobDispatcher::default_right());
        if (!root_job_handle) {
            log::error("userabi: could not make a handle to the root job");
            return Status::NoResource;
        }
        push_handle(std::move(root_job_handle), uandle_info(HandleType::JobDefault, 0));

        // vmex: the one capability that turns a VMO executable (design D3,
        // K18). Minted here and nowhere else, so the first process is the only
        // one that ever holds it, and it decides who gets it next. The
        // uandle_info's argument is the slot: the receiver asks for
        // SystemResource with the slot it wants.
        auto vmex_handle = make_system_resource_handle(RSRC_SYSTEM_VMEX_BASE, "vmex");
        if (!vmex_handle) {
            return Status::NoResource;
        }
        push_handle(std::move(vmex_handle),
                    uandle_info(HandleType::SystemResource, u16(RSRC_SYSTEM_VMEX_BASE)));

        // The vDSO's VMO, for the launcher the first process is to become (K23): it maps the vDSO
        // into each process it starts, and the kernel takes the mapping as the registration of that
        // process's vDSO range. The rights are the VMO defaults less Write plus Execute (design
        // D3): read, map and execute, never write, which no other object has over the vDSO's pages.
        // Execute is given because the kernel made this VMO itself.
        auto vdso_handle = object::Handle::make_from_existing(
            SHARED_VDSO.image.vmo.dispatcher(),
            (object::RIGHTS_DEFAULT_VMO & ~Rights::Write) | Rights::Execute);
        if (!vdso_handle) {
            log::error("userabi: could not make a handle to the vDSO's VMO");
            return Status::NoResource;
        }
        push_handle(std::move(vdso_handle), uandle_info(HandleType::VmoVdso, 0));

        if (TIME_PAGE_VMO.dispatcher()) {
            auto time_handle =
                object::Handle::make_from_existing(TIME_PAGE_VMO.dispatcher(), TIME_PAGE_RIGHTS);
            if (!time_handle) {
                log::error("userabi: could not make a handle to the vDSO time page");
                return Status::NoResource;
            }
            push_handle(std::move(time_handle), uandle_info(HandleType::VmoTimePage, 0));
        }

        if (MMIO_COUNTER_VMO.dispatcher()) {
            auto mmio_handle =
                object::Handle::make_from_existing(MMIO_COUNTER_VMO.dispatcher(), TIME_PAGE_RIGHTS);
            if (!mmio_handle) {
                log::error("userabi: could not make a handle to the clock MMIO page");
                return Status::NoResource;
            }
            push_handle(std::move(mmio_handle), uandle_info(HandleType::VmoClockPage, 0));
        }

        if (boot::options().debug_read()) {
            handles[count] = make_system_resource_handle(RSRC_SYSTEM_DEBUG_BASE, "debug");
            if (!handles[count]) {
                return Status::NoResource;
            }
            infos[count++] = uandle_info(HandleType::SystemResource, u16(RSRC_SYSTEM_DEBUG_BASE));
        }

        // sampling: the capability to run the sampling profiler, minted here
        // only, as vmex is. Always, not behind a boot option: a session costs
        // nothing until someone holding this starts one.
        handles[count] = make_system_resource_handle(RSRC_SYSTEM_SAMPLING_BASE, "sampling");
        if (!handles[count]) {
            return Status::NoResource;
        }
        infos[count++] = uandle_info(HandleType::SystemResource, u16(RSRC_SYSTEM_SAMPLING_BASE));

        // iommu: the capability to make an IOMMU, and with it BTIs and pins of
        // memory for a device to reach (iommu_create). Minted here only, as
        // vmex is, since holding it is being trusted to point a device at
        // memory; always, because nothing is pinned until someone holding it
        // asks.
        handles[count] = make_system_resource_handle(RSRC_SYSTEM_IOMMU_BASE, "iommu");
        if (!handles[count]) {
            return Status::NoResource;
        }
        infos[count++] = uandle_info(HandleType::SystemResource, u16(RSRC_SYSTEM_IOMMU_BASE));

        // The roots of the interrupt lines and of the I/O ports, minted here
        // only, as the System slots are: whoever holds them decides which
        // driver gets which line and which port. Neither reaches what the
        // kernel keeps for itself: a line one of the kernel's own observers is
        // on refuses every other attach, since none of them shares its line,
        // and the kernel's own ports are on the list validate_range()
        // refuses.
        handles[count] = make_root_resource_handle(RsrcKind::Irq, "irq");
        if (!handles[count]) {
            return Status::NoResource;
        }
        infos[count++] = uandle_info(HandleType::IrqResource, 0);
        handles[count] = make_root_resource_handle(RsrcKind::IoPort, "ioport");
        if (!handles[count]) {
            return Status::NoResource;
        }
        infos[count++] = uandle_info(HandleType::IoportResource, 0);
        // The root of the physical address space, minted here only, like the
        // two above. It reaches neither the kernel's own memory nor the
        // devices the kernel drives: validate_range() refuses both,
        // the root included.
        handles[count] = make_root_resource_handle(RsrcKind::MmIo, "mmio");
        if (!handles[count]) {
            return Status::NoResource;
        }
        infos[count++] = uandle_info(HandleType::MmioResource, 0);

        // The machine's ACPI tables, when the platform read them: a copy, so
        // there is nothing in it to unmap or to keep from a process, and
        // without Write.
        if (auto acpi_tables = make_acpi_tables_handle()) {
            handles[count] = std::move(acpi_tables);
            infos[count++] = uandle_info(HandleType::VmoAcpi, 0);
        }

        // The kernel's counters, when both VMOs could be made.
        {
            ustl::Box<object::Handle> counts;
            ustl::Box<object::Handle> names;
            make_counter_handles(counts, names);
            if (counts && names) {
                handles[count] = std::move(counts);
                infos[count++] = uandle_info(HandleType::VmoCounters, 0);
                handles[count] = std::move(names);
                infos[count++] = uandle_info(HandleType::VmoCounterNames, 0);
            }
        }

        // The previous boot's crash record, when there was one; taken out of
        // crashlog_vmo, so it is handed over once.
        if (CRASHLOG_VMO.dispatcher()) {
            handles[count] = object::Handle::make(std::move(CRASHLOG_VMO),
                                                  CRASHLOG_VMO_RIGHTS & CRASHLOG_RIGHTS);
            if (!handles[count]) {
                log::error("userabi: could not make a handle to the crash record");
                return Status::NoResource;
            }
            infos[count++] = uandle_info(HandleType::VmoCrashlog, 0);
        }

        // The boot image's slot, filled last: its uandle_info goes into the
        // message now, the handle only once the message is encoded, because
        // making the handle takes the image away from the kernel, and the
        // environment below is a set of views into the image's command line.
        auto const image_slot = count;
        infos[count++] = uandle_info(HandleType::VmoBootdata, 0);

        // Sized to hold the most this can ever write, so that encoding cannot
        // fail for want of room: the header, as many handle_infos as |infos|
        // holds, a program name of at most 63 bytes and its NUL
        // (boot::BootOptions keeps it in 64), and the environment
        // collect_user_options() has already bounded. sizeof(infos) rather
        // than a count, so a handle added above cannot outgrow the message.
        constexpr usize MESSAGE_BYTES = sizeof(ProcArgs) + sizeof(infos) + 64 + USER_OPTIONS_BYTES;
        u8 message[MESSAGE_BYTES];
        u32 length = 0;
        std::string_view const args[] = {program};
        auto const environ = collect_user_options();
        for (auto index = u32(0); index < environ.count; ++index) {
            log::info("userabi: passing {} to {}", environ.tokens[index], program);
        }
        if (auto const status = encode_process_args(message, {infos, count}, args,
                                                    {environ.tokens, environ.count}, {}, &length);
            Status::Ok != status) {
            log::error("userabi: could not encode the processargs: {}", to_string(status));
            return status;
        }

        handles[image_slot] = make_boot_image_handle();
        if (!handles[image_slot]) {
            return Status::NoResource;
        }

        ustl::Box<object::MessagePacket> packet;
        if (auto const status =
                object::MessagePacket::create({message, length}, handles, count, &packet);
            Status::Ok != status) {
            log::error("userabi: could not make the processargs packet: {}", to_string(status));
            return status;
        }
        if (auto const status = kernel_end.write(std::move(packet)); Status::Ok != status) {
            log::error("userabi: could not queue the processargs: {}", to_string(status));
            return status;
        }
        return Status::Ok;
    }

    /// Where the vDSO goes: between the image and the stack, at a fixed address as both of those
    /// are, since there is no ASLR. It is the mapping most worth randomising, being the only code
    /// in the address space that can enter the kernel; a per-process placement would replace this
    /// constant.
    constexpr VirtAddr VDSO_BASE = PROCESS_ASPACE_BASE + 8_mb;

    /// Maps the first user program's image and gives it a stack. |name| is a plain char const *
    /// because both the mapping and the process below want a C string.
    auto load_program(ustl::views::Span<u8 const> bytes, char const *name,
                      kelfload::Loader const &loader, object::VmaDispatcher &root_vma,
                      LoadedImage &out) -> Status {
        // Laid out in a VMO of its own, then mapped through the root VMA, which always maps for
        // ring 3 (User), by segment: each with its own protection, so that the code is executable
        // and not writable, the data writable and not executable, and RELRO read-only from the
        // start. Binding, which comes after, writes the relocations through the VMO rather than
        // through these mappings, so nothing has to be protected afterwards. Not sealed: only the
        // vDSO's mappings are.
        //
        // The VMO's handle goes when this returns; the mappings keep the VMO alive by their own
        // references.
        kelfload::ImageVmo image;
        auto status = kelfload::Loader::load(bytes, name, image);
        if (Status::Ok != status) {
            return status;
        }
        status = loader.map_segments(image, bytes, PROCESS_ASPACE_BASE, VmOptions::None, name,
                                     ELFLOAD_LOG, out.image);
        if (Status::Ok != status) {
            return status;
        }

        // A stack, backed by a paged VMO: unlike the image there is nothing to
        // copy into it, so zero-filled anonymous pages are exactly right and
        // no write() is needed. No Executable bit -- a stack that can be
        // executed is the classic way a buffer overflow becomes code
        // execution.
        object::KernelHandle<object::VmoDispatcher> stack_vmo;
        Rights stack_vmo_rights;
        status =
            object::VmoDispatcher::create_resident(USER_STACK_SIZE, stack_vmo, stack_vmo_rights);
        if (Status::Ok != status) {
            log::error("userboot: could not create the stack VMO: {}", to_string(status));
            return status;
        }

        //
        // At its fixed place, populated now, and never executable later
        // either: the ceiling is read and write.
        constexpr auto STACK_OPTIONS = VmOptions::PermRead | VmOptions::PermWrite |
                                       VmOptions::CanMapRead | VmOptions::CanMapWrite |
                                       VmOptions::Specific | VmOptions::MapRange;
        auto stack =
            root_vma.map(STACK_OPTIONS, USER_STACK_TOP - USER_STACK_SIZE - root_vma.vma()->base(),
                         *stack_vmo.dispatcher(), 0, USER_STACK_SIZE, "userboot-stack");
        if (stack.is_err()) {
            log::error("userboot: could not map a stack: {}", to_string(stack.unwrap_err()));
            return stack.unwrap_err();
        }

        // Grows down, so the thread starts at the top. Sixteen-byte aligned
        // because the x86-64 ABI requires it at a function boundary, and the
        // top of a page already is.
        out.stack_top = USER_STACK_TOP;
        return Status::Ok;
    }

    /// Maps the shared vDSO, which is the image every user program's imports
    /// are bound to, into the address space |loader| is for.
    ///
    /// By segment: its read-only data read-only, its code read and execute,
    /// nothing writable. The code is the only part executable, and the only
    /// part the kernel registers as the range a `syscall` is accepted from
    /// (VmaDispatcher::map()), so a program cannot jump into the vDSO's data
    /// and find a trap there that no stub put.
    auto map_vdso(kelfload::Loader const &loader, elfload::Image &out) -> Status {
        // Sealed, which the kernel requires of the vDSO's code: nothing may
        // unmap it or change its protection once it is the range system calls
        // are accepted from. The data is sealed too, so the image stays whole.
        auto const status = loader.map_segments(SHARED_VDSO.image, SHARED_VDSO.file, VDSO_BASE,
                                                VmOptions::Sealed, "vdso", ELFLOAD_LOG, out);
        if (Status::Ok != status) {
            return status;
        }

        // No magic or version check: a vDSO that does not export what the program imports fails by
        // name ("elfload: imported, but the exporter does not define it: ours_command_list") in
        // elfload::Binder when launch() binds the program, before anything runs.
        log::info("userboot: vdso mapped [{:X}, {:X})", out.base, out.base + out.span);
        return Status::Ok;
    }

    /// Maps the shared `VdsoTimePage` RAM VMO at `VDSO_TIME_PAGE_BASE`, and the optional companion
    /// MMIO counter VMO at `VDSO_MMIO_COUNTER_BASE`, both read-only and sealed.
    auto map_time_pages(object::VmaDispatcher &root_vma) -> Status {
        constexpr auto OPTIONS = VmOptions::PermRead | VmOptions::CanMapRead | VmOptions::Specific |
                                 VmOptions::Sealed | VmOptions::MapRange;

        if (TIME_PAGE_VMO.dispatcher()) {
            auto const mapped =
                root_vma.map(OPTIONS, vdso_time_page_offset(), *TIME_PAGE_VMO.dispatcher(), 0,
                             PAGE_SIZE, "vdso-time");
            if (mapped.is_err()) {
                log::error("userboot: could not map the vDSO time page: {}",
                           to_string(mapped.unwrap_err()));
                return mapped.unwrap_err();
            }
            log::info("userboot: vDSO time page mapped at {:X}", VDSO_TIME_PAGE_BASE);
        }

        if (MMIO_COUNTER_VMO.dispatcher()) {
            auto const mapped =
                root_vma.map(OPTIONS, vdso_mmio_counter_offset(), *MMIO_COUNTER_VMO.dispatcher(), 0,
                             PAGE_SIZE, "clock-mmio");
            if (mapped.is_err()) {
                log::error("userboot: could not map the clock MMIO page: {}",
                           to_string(mapped.unwrap_err()));
                return mapped.unwrap_err();
            }
            log::info("userboot: clock MMIO page mapped at {:X}", VDSO_MMIO_COUNTER_BASE);
        }

        return Status::Ok;
    }

    /// st_value and size of |name| in the published-offset table, or an error.
    /// One record is "name 0xvaddr size".
    auto published_record(ustl::views::Span<u8 const> table, std::string_view const name,
                          u64 &vaddr, u64 &size) -> Status {
        auto cursor = std::string_view{reinterpret_cast<char const *>(table.data()), table.size()};
        while (!cursor.empty()) {
            auto const end = cursor.find('\n');
            auto line = cursor.substr(0, end == std::string_view::npos ? cursor.size() : end);
            cursor.remove_prefix(line.size() + (end == std::string_view::npos ? 0 : 1));
            if (line.empty() || line.starts_with('#')) {
                continue;
            }
            auto const name_end = line.find(' ');
            if (name_end == std::string_view::npos || line.substr(0, name_end) != name) {
                continue;
            }
            line.remove_prefix(name_end + 1);
            auto const value_end = line.find(' ');
            if (value_end == std::string_view::npos || !line.starts_with("0x")) {
                return Status::BadState;
            }
            auto const value_text = line.substr(2, value_end - 2);
            auto const size_text = line.substr(value_end + 1);
            vaddr = 0;
            size = 0;
            for (auto const digit: value_text) {
                vaddr <<= 4;
                if (digit >= '0' && digit <= '9') {
                    vaddr += static_cast<u64>(digit - '0');
                } else if (digit >= 'a' && digit <= 'f') {
                    vaddr += static_cast<u64>(digit - 'a' + 10);
                } else {
                    return Status::BadState;
                }
            }
            for (auto const digit: size_text) {
                if (digit < '0' || digit > '9') {
                    return Status::BadState;
                }
                size = size * 10 + static_cast<u64>(digit - '0');
            }
            return Status::Ok;
        }
        return Status::NotFound;
    }

    /// VMO offset of |name|, whose published size must be |expect_size|.
    auto published_offset(ustl::views::Span<u8 const> table, std::string_view const name,
                          u64 const expect_size, kelfload::ImageVmo const &image, u64 &offset)
        -> Status {
        u64 vaddr = 0;
        u64 size = 0;
        if (auto const status = published_record(table, name, vaddr, size); status != Status::Ok) {
            log::error("userabi: vdso.published has no {}", name);
            return status;
        }
        if (size != expect_size || VirtAddr{vaddr} < image.image_base ||
            (VirtAddr{vaddr} - image.image_base) + size > image.span) {
            log::error("userabi: {} is {:#x}+{}, image base {:#x}", name, vaddr, size,
                       image.image_base);
            return Status::InvArgs;
        }
        offset = VirtAddr{vaddr} - image.image_base;
        return Status::Ok;
    }

    /// Lays the vDSO out once, for launch() to map into every process.
    auto lay_out_vdso(phys::KernelPackage const &package) -> Status {
        auto const file = package.file(VDSO_FILE);
        if (file.is_err()) {
            log::error("userabi: '{}' is not in the kernel package: {}", VDSO_FILE,
                       to_string(file.unwrap_err()));
            return file.unwrap_err();
        }

        kelfload::ImageVmo image;
        if (auto const status = kelfload::Loader::load(file.unwrap(), "vdso", image);
            Status::Ok != status) {
            return status;
        }

        // The vDSO's shape, checked once here rather than trusted: exactly one
        // executable segment, which becomes the only range of it the kernel
        // accepts a `syscall` from, and nothing writable, since every process
        // maps the same pages. A vDSO built otherwise -- linked without
        // -z rodynamic, say, so that .dynamic gets a writable segment -- stops
        // the boot here, with the reason, instead of being mapped in a shape
        // the registration rule was not written for. RELRO counts as
        // writable though it is mapped read-only: it is what a loader writes
        // once, and nothing relocates the vDSO.
        elfload::MappingPagesList mappings;
        if (auto const status = elfload::mapping_pages(ELFLOAD_LOG, file.unwrap(), mappings);
            Status::Ok != status) {
            log::error("userabi: the vDSO cannot be mapped by segment");
            return status;
        }
        auto code = object::VmoDispatcher::VdsoCode{};
        auto executable = usize{0};
        for (auto const &mapping: mappings) {
            if (mapping.write || mapping.relro) {
                log::error("userabi: the vDSO has a writable segment at +{:#x}", mapping.offset);
                return Status::InvArgs;
            }
            if (mapping.execute) {
                code = {.offset = mapping.offset, .size = mapping.size};
                executable += 1;
            }
        }
        if (executable != 1) {
            log::error("userabi: the vDSO has {} executable segments, not one", executable);
            return Status::InvArgs;
        }

        auto const pages = image.span / PAGE_SIZE;
        // Marked before anything can map it: from here an executable mapping
        // of this VMO, of exactly |code|, registers an address space's vDSO
        // range (VmaDispatcher::map()).
        image.vmo.dispatcher()->mark_vdso(code);

        // Verify the published version word inside the vDSO's read-only data so we catch a
        // mismatched vDSO image at boot. Dynamic time state lives in the separate `VdsoTimePage`
        // RAM VMO exported through `kernel/object` below, never mutated inside the vDSO ELF VMO.
        auto const table = package.file(VDSO_PUBLISHED);
        if (table.is_err()) {
            log::error("userabi: '{}' is not in the kernel package: {}", VDSO_PUBLISHED,
                       to_string(table.unwrap_err()));
            return table.unwrap_err();
        }
        auto &vmo = image.vmo.dispatcher().as_ref_mut();
        u64 version_at = 0;
        if (auto const status = published_offset(table.unwrap(), "ours_published_version_word",
                                                 sizeof(u64), image, version_at);
            status != Status::Ok) {
            return status;
        }
        u64 version = 0;
        if (vmo.read(&version, version_at, sizeof(version)) != Status::Ok || version != 1) {
            log::error("userabi: published version at +{:#x} is {}, not 1", version_at, version);
            return Status::InvArgs;
        }

        SHARED_VDSO.image = std::move(image);
        SHARED_VDSO.file = file.unwrap();
        log::info("userabi: vdso laid out once, {} page(s), code at +{:#x} ({} page(s)), shared by "
                  "every process",
                  pages, code.offset, code.size / PAGE_SIZE);

        // Export the hardware-agnostic VdsoTimePage VMO (and optional companion MMIO counter VMO
        // when the active clock source uses ClockReadMode::Mmio64) through kernel/object.
        auto time_vmos = object::create_vdso_time_vmos();
        if (time_vmos.is_err()) {
            log::error("userabi: could not export vDSO time VMOs: {}",
                       to_string(time_vmos.unwrap_err()));
            return time_vmos.unwrap_err();
        }
        TIME_PAGE_VMO = std::move(time_vmos.unwrap().time_page);
        MMIO_COUNTER_VMO = std::move(time_vmos.unwrap().mmio_counter);
        log::info("userabi: vDSO time page ready (companion MMIO counter: {})",
                  MMIO_COUNTER_VMO.dispatcher() ? "present" : "none");
        return Status::Ok;
    }
    /// Starts the program |name| from |package| as a new process under |job|,
    /// with |bootstrap| (which may be empty) as the one handle it holds; the
    /// program receives the handle's value in %rdi and its vDSO's base in %rsi.
    ///
    /// Maps the image and the vDSO (mapping the vDSO's VMO is what registers its
    /// range, VmaDispatcher::map()), binds the image's imports to the vDSO, gives
    /// it a 64 KiB stack, and starts its thread. A handle to the new process's
    /// root VMA goes into |root_vma_out|, and one to the process itself into
    /// |process_out|, when they are not null, for the caller to put in the
    /// processargs it writes on the other end of |bootstrap|.
    ///
    /// The kernel starts one program this way, userboot (userboot_init()); every
    /// other is started from user space by a launcher (system/lib/launch).
    /// Only files in the kernel package, which the kernel itself loaded:
    /// nothing here parses ELF a user program supplied.
    auto launch(phys::KernelPackage const &package, ustl::Arc<object::JobDispatcher> job,
                std::string_view const name, ustl::Box<object::Handle> bootstrap,
                ustl::Box<object::Handle> *const root_vma_out,
                ustl::Box<object::Handle> *const process_out) -> Status {
        // A C string for the process and the mappings, and a hard limit: a name
        // cut short would be looked up, not found, and reported as missing.
        ProgramName program{};
        if (name.size() >= sizeof(program.text)) {
            return Status::OutOfRange;
        }
        std::memcpy(program.text, name.data(), name.size());

        // The vDSO is in the package beside the programs, but it is not one:
        // it is mapped into every process by this function, and a process
        // started *from* it would begin at an e_entry that means nothing.
        // check_program() below would refuse it as well, for its entry lying in
        // a non-executable segment; it is named here so the refusal says why.
        if (program.view() == VDSO_FILE) {
            log::error("userabi: '{}' is the vDSO, not a program", program.view());
            return Status::InvArgs;
        }

        auto const image = package.file(program.view());
        if (image.is_err()) {
            log::error("userabi: '{}' is not in the kernel package: {}", program.view(),
                       to_string(image.unwrap_err()));
            return Status::NotFound;
        }

        // Checked before the process exists, not left to the loader: a process that dies on its
        // first instruction is a worse answer to the caller than an error from this call.
        if (auto const status = elfload::check_program(ELFLOAD_LOG, image.unwrap());
            Status::Ok != status) {
            log::error("userabi: '{}' is not a program this kernel can start", program.view());
            return status;
        }

        log::info("userboot: found '{}', {} bytes of ELF", program.view(), image.unwrap().size());

        // One call builds both the process and the only object that may map into
        // it. They come back together because neither is useful alone: a process
        // with no root VMA cannot be given any memory, and a VMA dispatcher with
        // no process names a region nothing will ever run in.
        object::KernelHandle<object::ProcessDispatcher> process;
        object::KernelHandle<object::VmaDispatcher> root_vma;
        Rights process_rights;
        Rights root_vma_rights;
        auto status = object::ProcessDispatcher::create(job, program.text, process, process_rights,
                                                        root_vma, root_vma_rights);
        if (Status::Ok != status) {
            log::error("userabi: could not create the process: {}", to_string(status));
            return status;
        }

        // One loader for this process's address space: every image it is built
        // out of goes through the same one, and the object that may map into it is
        // what they have in common.
        kelfload::Loader const loader{*root_vma.dispatcher()};

        LoadedImage loaded;
        status = load_program(image.unwrap(), program.text, loader, *root_vma.dispatcher(), loaded);
        if (Status::Ok != status) {
            return status;
        }

        log::info("userboot: mapped [{:X}, {:X}) into its own aspace, entry at {:X}, stack {:X}",
                  loaded.image.base, loaded.image.base + loaded.image.span, loaded.image.entry,
                  loaded.stack_top);

        // The vDSO, mapped into the same address space. It is what the program
        // enters the kernel through, and the only thing that can: the syscall
        // path kills a process whose `syscall` instruction does not lie wholly
        // inside the range that mapping the vDSO registers (VmaDispatcher::map()).
        if (!SHARED_VDSO.ready()) {
            log::error("userabi: launch('{}') before the vDSO was laid out", name);
            return Status::BadState;
        }

        elfload::Image vdso;
        status = map_vdso(loader, vdso);
        if (Status::Ok != status) {
            return status;
        }

        status = map_time_pages(*root_vma.dispatcher());
        if (Status::Ok != status) {
            return status;
        }

        // Both images are placed, so the program's imports can be resolved against
        // the vDSO's exports. This has to happen before the thread starts and
        // after both load addresses are known, which is the only reason the
        // program is not simply bound as it is mapped.
        auto const binder = elfload::Binder::from(ELFLOAD_LOG, SHARED_VDSO.file, vdso);
        if (binder.is_err()) {
            log::error("userboot: the vDSO cannot be bound against: {}",
                       to_string(binder.unwrap_err()));
            return binder.unwrap_err();
        }
        status = binder.unwrap().bind(ELFLOAD_LOG, image.unwrap(), loaded.image);
        if (Status::Ok != status) {
            return status;
        }

        // Nothing to record: mapping the vDSO's VMO is what registered its range,
        // on the address space, and the syscall path reaches it through the thread
        // that trapped (VmaDispatcher::map()).

        // The thread comes from the object layer too: ThreadDispatcher::create()
        // makes the dispatcher, start() below makes its kernel thread with the
        // aspace wiring (it knows the process), and the trampoline builds the
        // frame that enters ring 3.
        object::KernelHandle<object::ThreadDispatcher> thread;
        status = object::ThreadDispatcher::create(process.dispatcher(), program.text, &thread);
        if (Status::Ok != status) {
            log::error("userabi: could not create the entry thread: {}", to_string(status));
            return status;
        }

        // The root VMA goes back to whoever asked for the launch, who puts it in
        // the processargs it writes once this returns: the one message a process
        // gets is written after the process exists, as a launcher does it --
        // first process_create, which hands back the root VMA, then the message
        // (design 3.2). Made before the thread starts, so that a handle that
        // cannot be made fails the launch rather than leaving a process running
        // that nobody can give its region to.
        if (root_vma_out) {
            *root_vma_out = object::Handle::make(std::move(root_vma), root_vma_rights);
            if (!*root_vma_out) {
                return Status::NoResource;
            }
        }
        // The process's handle to itself, with every right its creator got
        // (process_rights), as each launcher in user space hands one over. A
        // second holder beside |process|, which start() below still needs:
        // the user handle is counted, and closing it later leaves a running
        // process running.
        if (process_out) {
            *process_out = object::Handle::make_from_existing(process.dispatcher(), process_rights);
            if (!*process_out) {
                return Status::NoResource;
            }
        }

        log::info("userabi: '{}' starts with {}", program.view(),
                  bootstrap ? "a bootstrap handle" : "no handle");

        // The same call a user-space launcher makes (process_start): the one
        // handle the program starts with goes into its own table and its value
        // into %rdi -- a process may also start with none (%rdi = 0) -- and a
        // thread is told where in user space to begin.
        //
        // %rsi is the vDSO's base. It is not needed to make a system call -- the
        // program's imports are bound before it runs -- but it is the one fact
        // about its own address space a program cannot otherwise find, and a
        // runtime that walks its own stack or binds itself later (P2) wants it.
        status = process.dispatcher()->start(*thread.dispatcher(), loaded.image.entry,
                                             initial_stack_pointer(loaded.stack_top),
                                             std::move(bootstrap), std::to_underlying(vdso.base));
        if (Status::Ok != status) {
            log::error("userabi: could not start '{}': {}", program.view(), to_string(status));
            return status;
        }

        // Every handle in this function goes out of scope here, and nothing leaks:
        // the kernel thread holds the ThreadDispatcher, which holds the
        // ProcessDispatcher, which owns the address space the mappings live in.
        // The VMA and VMO dispatchers were the objects that were *allowed* to
        // create those mappings, not the things that hold them.
        return Status::Ok;
    }
} // namespace

auto stash_crashlog(std::string_view const text) -> void {
    if (text.empty()) {
        return;
    }
    auto const size = ustl::round_up(text.size(), PAGE_SIZE);
    object::KernelHandle<object::VmoDispatcher> vmo;
    Rights rights;
    if (auto const status = object::VmoDispatcher::create_resident(size, vmo, rights);
        Status::Ok != status) {
        log::warn("userabi: no VMO for the crash record: {}", to_string(status));
        return;
    }
    if (auto const status = vmo.dispatcher()->write(text.data(), 0, text.size());
        Status::Ok != status) {
        log::warn("userabi: could not copy the crash record: {}", to_string(status));
        return;
    }
    CRASHLOG_VMO = std::move(vmo);
    CRASHLOG_VMO_RIGHTS = rights;
}

auto userboot_init() -> void {
    // The kernel package as physload decompressed it, handed over
    // (BootPackageHandoff::kernel_storage) and viewed in place through the physmap: nothing is
    // allocated or decompressed here.
    auto const package = boot::kernel_package();
    if (package.is_err()) {
        log::error("userboot: no kernel package: {}", to_string(package.unwrap_err()));
        return;
    }

    // Listing the whole package rather than going straight for the one file
    // is worth the few lines: the names come from the GN packaging rules,
    // and a mismatch between what the build installs and what this looks up
    // is otherwise invisible -- find() just answers NotFound and says
    // nothing about what *is* there.
    auto const &bootfs = package.unwrap().bootfs();
    log::info("userboot: kernel package holds {} files", bootfs.file_count());
    for (auto index = u32(0); index < bootfs.file_count(); ++index) {
        log::info("userboot:   {} ({} bytes)", bootfs.file_name(index),
                  bootfs.file_data(index).size());
    }

    // The vDSO, once, before the first process: no process can run without
    // it, so failing here is failing to start user space at all.
    if (auto const status = lay_out_vdso(package.unwrap()); Status::Ok != status) {
        log::error("userabi: could not lay out the vDSO: {}", to_string(status));
        return;
    }

    // The user BootFS is not in the package: that is the boot image's
    // StorageBootFs item, which userboot unpacks.

    // The userboot program, always: `kernel.select.userboot` only picks which
    // build of it (see boot::BootOptions::userboot()), and what runs after it
    // is its own decision, from the `userboot.next` that write_bootstrap()
    // forwards. A name that is not in the package is a hard error rather
    // than something to fall back from: the image said which userboot it
    // wants, and quietly starting a different program would turn a packaging
    // mistake into a boot that looks fine and is not the one that was
    // configured.
    auto const program = boot::options().userboot();

    // The first process starts like every other one on the runtime: a
    // bootstrap channel in %rdi with a processargs message on it. The process
    // first, then the message (write_bootstrap()): its root VMA is one of the
    // handles in it, and that only exists once launch() has made the process.
    // The runtime waits for the message, so a thread that starts before it
    // lands just waits. What it gets is its root VMA, the root job, the boot
    // image and the user-space options -- everything userboot needs to
    // start the next program and hand the rest on to it.
    object::KernelHandle<object::ChannelDispatcher> kernel_end;
    auto bootstrap = make_bootstrap_channel(kernel_end);
    if (!bootstrap) {
        return;
    }

    ustl::Box<object::Handle> root_vma;
    ustl::Box<object::Handle> process;
    auto const status = launch(package.unwrap(), object::JobDispatcher::root_job(), program,
                               std::move(bootstrap), &root_vma, &process);
    if (Status::Ok != status) {
        log::error("userboot: {}={} could not be started: {}", boot::BootOptions::USERBOOT_OPTION,
                   program, to_string(status));
        return;
    }

    log::info("userabi: handing {} its processargs: its root VMA, the root job and the boot "
              "image",
              program);
    // A failure is said inside. The process is already running, and with the
    // kernel's end dropped below it sees PEER_CLOSED and no message, and ends
    // itself (ort::EXIT_START_FAILED).
    auto _ =
        write_bootstrap(*kernel_end.dispatcher(), program, std::move(root_vma), std::move(process));
}
} // namespace userabi
