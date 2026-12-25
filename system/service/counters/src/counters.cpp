/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// counters -- the counters service: the kernel's measurement counters as the directory `counters`,
/// a file for each counter and a directory for each group, read only, plus `.names` and `.counts`
/// at the root for zero-copy VMO mapping by higher-level metrics services.
#include <ours/counters.hpp>
#include <ours/port.hpp>
#include <ours/process_args.hpp>
#include <ours/rights.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <array>
#include <span>

#include <cstddef>

#include <counters/counter_set.hpp>
#include <counters/table.hpp>
#include <counters_service/handler.hpp>
#include <ddk/ddk.hpp>
#include <ioservice/outgoing.hpp>
#include <loop/loop.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ort/startup.hpp>
#include <prot/counters_client.hpp>
#include <ustl/lazy_init.hpp>

namespace {
using ours::Status;
using ours::Uandle;

/// The Loop's slots: one for each connection to the outgoing directory, which is every object a
/// client has open.
constexpr auto SLOTS = ioservice::Outgoing::MAX_CONNECTIONS;

// Each slot in use holds one live wait on the port (<loop/loop.hpp>).
static_assert(SLOTS <= ours::PORT_MAX_OBSERVERS);

// The descriptors follow the table in the names' VMO, so they are aligned where the table is.
static_assert(sizeof(ours::CounterTable) % alignof(ours::CounterDescriptor) == 0);

/// Says |what| failed with |status|, on the debug console.
auto report(std::string_view const what, Status const status) -> void {
    auto _ = ort::debug_line({"counters: ", what, ": ", ours::to_string(status)});
}

// What the program keeps, outside the stack: constinit, because nothing runs a user program's
// dynamic initialisers. ustl::LazyInit is raw storage that main() builds each object in.
constinit ustl::LazyInit<ioservice::Outgoing::Storage> OUTGOING_STORAGE;
constinit ustl::LazyInit<counters::CounterSet> COUNTERS;
constinit ustl::LazyInit<counters_service::Handler> HANDLER;
constinit std::array<loop::Slot, SLOTS> SLOT_STORAGE{};

/// The bytes of |vmo|, mapped read only into this process. The mapping lasts as long as the
/// program, which is what the Index (it keeps views of the names) and the Reader ask of it.
auto map(Uandle const vma, Uandle const vmo) -> ustl::Result<std::span<std::byte const>, Status> {
    auto size = u64{0};
    if (auto const status = ours::vmo_get_size(vmo, &size); status != Status::Ok) {
        return ustl::err(status);
    }
    auto at = ours::VirtAddr{0};
    if (auto const status = ours::vma_map(vma, ours::VmOptions::PermRead, 0, vmo, 0, size, &at);
        status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(std::span<std::byte const>{reinterpret_cast<std::byte const *>(at),
                                               static_cast<usize>(size)});
}

auto close_handles(prot::counters::Handles const handles) -> void {
    auto _ = ours::uandle_close(handles.names);
    auto _ = ours::uandle_close(handles.counts);
}

/// Maps the two VMOs, checks the table, and builds the Index and the Reader from them.
/// Returns the two read-only VMO handles so Handler can expose them via get_backing_memory().
auto prepare(Uandle const vma) -> ustl::Result<prot::counters::Handles, Status> {
    auto const handles = prot::counters::get();
    if (handles.is_err()) {
        report("cannot get the counters", handles.unwrap_err());
        return ustl::err(handles.unwrap_err());
    }
    auto const names = map(vma, handles.unwrap().names);
    if (names.is_err()) {
        close_handles(handles.unwrap());
        report("cannot map the descriptors", names.unwrap_err());
        return ustl::err(names.unwrap_err());
    }
    auto const counts = map(vma, handles.unwrap().counts);
    if (counts.is_err()) {
        close_handles(handles.unwrap());
        report("cannot map the counts", counts.unwrap_err());
        return ustl::err(counts.unwrap_err());
    }

    auto const layout = counters::read_layout(names.unwrap(), counts.unwrap());
    if (layout.is_err()) {
        close_handles(handles.unwrap());
        report("the table is not one it can read", layout.unwrap_err());
        return ustl::err(layout.unwrap_err());
    }
    auto const &table = layout.unwrap().table;
    auto &set = *COUNTERS.init();
    if (auto const built = set.build(layout.unwrap(), counts.unwrap()); built.is_err()) {
        close_handles(handles.unwrap());
        auto const refused = built.unwrap_err();
        char number[10];
        auto _ = ort::debug_line({"counters: cannot name counter ",
                                  ort::decimal(static_cast<u32>(refused.descriptor), number)});
        report("the names are not a tree", refused.status);
        return ustl::err(refused.status);
    }

    char cpus[10];
    char many[10];
    auto _ = ort::debug_line({"counters: serving ", ort::decimal(table.counter_count, many),
                              " counters of ", ort::decimal(table.cpu_count, cpus), " CPUs"});
    return ustl::ok(handles.unwrap());
}

auto duplicate_readonly_vmo(Uandle const source) -> ustl::Result<Uandle, Status> {
    auto dup = Uandle::Invalid;
    if (auto const status = ours::uandle_duplicate(source, ours::Rights::SameRights, &dup);
        status != Status::Ok) {
        return ustl::err(status);
    }
    return ustl::ok(dup);
}
} // namespace

auto main(int, char **) -> int {
    // The server end of the outgoing directory, which the root made when it resolved this
    // component and hands every component with a program.
    auto const directory_request =
        ddk::startup_handle(ours::HandleType::DirectoryRequest, "a DirectoryRequest handle");
    if (directory_request.is_err()) {
        return 1;
    }
    auto const vma = ddk::startup_handle(ours::HandleType::VmaRoot, "VmaRoot");
    if (vma.is_err()) {
        return 1;
    }

    auto const vmos = prepare(vma.unwrap());
    if (vmos.is_err()) {
        return 1;
    }

    auto port = Uandle::Invalid;
    if (auto const status = ours::port_create(ours::PortCreateOptions::None, &port);
        status != Status::Ok) {
        report("cannot make its port", status);
        return 1;
    }
    loop::Loop loop(port, SLOT_STORAGE);
    ioservice::Outgoing outgoing(*OUTGOING_STORAGE.init(), loop);
    auto &handler = *HANDLER.init(*COUNTERS.data(), vmos.unwrap().names, vmos.unwrap().counts,
                                  &duplicate_readonly_vmo);

    if (auto const added = outgoing.add_handler("/counters", handler); added.is_err()) {
        report("cannot add its directory", added.unwrap_err());
        return 1;
    }
    if (auto const status = outgoing.serve(directory_request.unwrap()); status != Status::Ok) {
        report("cannot serve its outgoing directory", status);
        auto _ = ours::uandle_close(directory_request.unwrap());
        return 1;
    }

    // run() comes back only when the port itself fails.
    report("its Loop stopped", loop.run(ours::INSTANT_INFINITE));
    return 1;
}
