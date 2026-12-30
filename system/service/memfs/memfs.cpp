/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// memfs -- a writable filesystem in memory: directories and files a client creates, writes and
/// reads back over ours.io.
///
/// dev's meta/root.cm starts it as the eager child `memfs` and offers its directory `tmp` to
/// fshost, whose tree mounts it at the entry `tmp`; a client of /vfs therefore reaches these files
/// at /vfs/tmp/..., through fshost's forwarded Open. Nothing here is executable, and GetBackingMemory
/// answers NotSupported.
///
/// The objects are the Loop, one port and a slot per connection, and the memfs::Server on it
/// (server.hpp), which owns the files (filesystem.hpp). They last as long as this process.
#include <ours/port.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <array>

#include "server.hpp"
#include <loop/loop.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ort/startup.hpp>
#include <ustl/lazy_init.hpp>

namespace {
using ours::Status;
using ours::Uandle;

/// What all files together may hold. Their memory is the kernel's, so without a limit one program
/// that writes without end would leave none for the rest: an eighth of the default machine's
/// 512 MiB. A machine with less than that to spare runs out first (at 60 MiB with 128 MiB in all),
/// and the write is answered NoMemory instead of NoSpace.
constexpr auto CAPACITY = u64{64} << 20;

// Outside the stack, which the tables would not fit; a user program runs no dynamic initialisers,
// so main() builds the server.
constinit ustl::LazyInit<memfs::Server> SERVER;
constinit std::array<loop::Slot, memfs::Server::SLOTS> SLOT_STORAGE{};
} // namespace

auto main(int, char **) -> int {
    auto const directory_request = ort::take_startup_handle(ours::HandleType::DirectoryRequest, 0);
    if (directory_request == Uandle::Invalid) {
        auto _ = ort::debug_line("memfs: started without a DirectoryRequest handle");
        return 1;
    }

    auto port = Uandle::Invalid;
    if (auto const status = ours::port_create(ours::PortCreateOptions::None, &port);
        status != Status::Ok) {
        auto _ = ort::debug_line({"memfs: cannot make its port: ", ours::to_string(status)});
        auto _ = ours::uandle_close(directory_request);
        return 1;
    }
    loop::Loop loop(port, SLOT_STORAGE);
    if (auto const status = SERVER.init(loop, CAPACITY)->serve(directory_request);
        status != Status::Ok) {
        auto _ = ort::debug_line(
            {"memfs: cannot serve its outgoing directory: ", ours::to_string(status)});
        auto _ = ours::uandle_close(directory_request);
        return 1;
    }

    // Stop ends the program from inside an on_signals(); run() comes back
    // only when the port itself fails.
    auto _ = ort::debug_line(
        {"memfs: its Loop stopped: ", ours::to_string(loop.run(ours::INSTANT_INFINITE))});
    return 1;
}
