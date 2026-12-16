/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
///
/// volume-manager -- the logical volume layer (the LVM round): it scans
/// the block devices its manifest routes to it for PV headers, assembles
/// the volume group, and serves the group's logical volumes as
/// ours.block.Block -- the same protocol the device drivers speak, so the
/// filesystem on top cannot tell an LV from a partition-sized disk, and
/// does not: the logical addressing is this component's.
///
/// The scan: each routed device is read at its first sectors, where a PV
/// header names itself -- magic, version, CRC, the VG it belongs to and
/// the segments this PV carries. A device without one is not a PV; a
/// device with one joins the group. The group is complete when every
/// segment's PV joined and every striped LV's legs are all present; then
/// the served LV answers as a block device whose geometry is its own.
///
/// A device that is not a PV may still be a disk the filesystem is meant
/// to use: the filesystem's only route to a block device runs through this
/// component, so a machine whose disk carries a partition table and no
/// volume group would otherwise have no filesystem at all. The first such
/// device that names a GPT is kept apart, and when no complete group forms
/// it is served as it is. A device that names no GPT is not served: the
/// filesystem lays a volume on a device that names no partition table, and
/// it would do that to a blank disk, to a foreign filesystem's, or to a PV
/// whose header is damaged.
///
/// The objects:
///   - the device clients, one per route, constructed in place on the
///     scan's ends and kept for the component's life (the process carries
///     no heap; the servers drive them one call at a time): the joined
///     PVs' and the plain disk's;
///   - the group, assembled from the headers the scan found;
///   - the LV server, block_server's subclass over the group -- the
///     requests split into runs, one PV call per run -- or, with no group,
///     the passthrough server over the plain disk, one call per request;
///   - the Loop, the outgoing directory, and the one served protocol.
///
/// The events: the root routes the device drivers' ours.block.Block to
/// this component under the names its manifest uses; the scan reads each;
/// the complete group's first LV is served, and the filesystem routes to
/// it open the LV and never the disk. Without a complete group the plain
/// disk is served the same way, under the same name.
///
/// Resident, as the drivers are: a scan that finds no complete group is
/// an answer, not an exit -- the component serves nothing and waits. One
/// group, its first LV served this round; multi-LV exposure is the
/// device tree's work (dev/class/block), a later round's.
#include <ours/process_args.hpp>
#include <ours/status.hpp>
#include <ours/time.hpp>
#include <ours/types.hpp>
#include <ours/vdso.hpp>

#include <algorithm>
#include <array>
#include <memory>
#include <span>
#include <string_view>

#include <block_server/block_server.hpp>
#include <ddk/ddk.hpp>
#include <fsio/fsio.hpp>
#include <ioservice/outgoing.hpp>
#include <loop/loop.hpp>
#include <ort/debug.hpp>
#include <ort/main.hpp>
#include <ort/spin_hint.hpp>
#include <ort/startup.hpp>
#include <ours_gpt/ours_gpt.hpp>
#include <prot/block.hpp>
#include <ustl/lazy_init.hpp>
#include <ustl/result.hpp>
#include <volume/lv_server.hpp>
#include <volume/passthrough_server.hpp>
#include <volume/volume.hpp>
#include <wire/wire.hpp>

namespace {
using ours::Status;
using ours::Uandle;

/// The routes the scan reads PVs from: the root offers the device
/// drivers' ours.block.Block here under these names, one per driver that
/// carries a disk this machine may grow a volume on. A name the namespace
/// does not answer (no such use, or the driver went) is a device absent,
/// an answer and not a failure.
constexpr std::array PV_ROUTES = {std::string_view{"/svc/ours.block.Pv"},
                                  std::string_view{"/svc/ours.block.Pv2"}};

/// How many PVs this machine routes: one per route above, and the bound
/// the group's own mapping carries further.
constexpr auto MAX_PVS = PV_ROUTES.size();

/// The LV the component serves: the group's first. Multi-LV exposure is
/// the device tree's work, a later round's.
constexpr u16 SERVED_LV = 0;

/// Reads the device's first sectors and decodes a PV header: the primary
/// at LBA 0, the secondary at LBA HEADER_SECTORS -- either answering.
/// NotFound when the device names none, which is how a plain disk skips.
auto read_pv_header(prot::block::Client &client, volume::Header &header) -> Status {
    auto sectors = std::array<u8, 2 * volume::HEADER_SECTORS * volume::SECTOR_BYTES>{};
    if (auto const status = client.read(0, 2 * volume::HEADER_SECTORS, sectors);
        status != Status::Ok) {
        return status;
    }
    for (auto copy = usize{0}; copy < volume::HEADER_SECTORS; ++copy) {
        auto const at =
            std::span<u8 const>{sectors}.subspan(copy * volume::HEADER_BYTES, volume::HEADER_BYTES);
        auto const decoded = volume::decode_header(at);
        if (decoded.is_ok()) {
            header = decoded.unwrap();
            return Status::Ok;
        }
    }
    return Status::NotFound;
}

/// Whether the device names a GPT: the one thing that makes a disk with no
/// PV header one to serve as it is. A GPT that cannot be read through (a
/// failed CRC, a block that is not 512 bytes) is the filesystem's refusal
/// too, so it is not served either.
auto names_gpt(prot::block::Client &client) -> bool {
    auto partitions = std::array<ours_gpt::Partition, 16>{};
    return ours_gpt::read(client, volume::SECTOR_BYTES, std::span{partitions}).is_ok();
}

/// The device clients, one per route, constructed in place on the scan's
/// ends: the process carries no heap, and the clients' buffers live here for
/// its life. A route has a slot of its own, so the plain disk's client
/// survives the routes scanned after it.
constinit std::array<ustl::LazyInit<prot::block::Client>, PV_ROUTES.size()> DEVICE_CLIENTS{};

/// The scan's answer: the headers that joined -- in route order, each
/// naming the PV index its group gives it -- and the clients they were read
/// through, constructed on the device clients above, their ends still open.
/// |plain| is the first device that is no PV and names a GPT, with its
/// client, still open; null when there is none.
///
/// A client owns its end: destroying it is how a connection is given back,
/// and a slot is constructed again only after its client was destroyed.
struct Scan {
    std::array<volume::Header, MAX_PVS> headers{};
    std::array<prot::block::Client *, MAX_PVS> clients{};
    /// Whether the group took the header of the same slot: a header it
    /// refused (two disks naming one PV index) has no say in which client
    /// answers for that index.
    std::array<bool, MAX_PVS> joined{};
    usize count = 0;
    prot::block::Client *plain = nullptr;
};

/// Gives back the plain disk's connection, when the round that found it did
/// not need it: a retry starts clean, and a group that completed has no use
/// for a second way to a disk.
auto release_plain(Scan &found) -> void {
    if (found.plain != nullptr) {
        std::destroy_at(found.plain);
        found.plain = nullptr;
    }
}

/// Gives back the connections of the PVs a round found, when the round did
/// not complete a group: a driver serves a few clients (two, for virtio-blk)
/// and frees a place only when its client's end closes, so a round that kept
/// its ends would leave the next one, and the third at the latest, with no
/// place to connect to.
auto release_joined(Scan &found) -> void {
    for (auto index = usize{0}; index < found.count; ++index) {
        std::destroy_at(found.clients[index]);
        found.clients[index] = nullptr;
    }
    found.count = 0;
}

auto scan() -> Scan {
    auto scan = Scan{};
    for (auto route_index = usize{0}; route_index < PV_ROUTES.size(); ++route_index) {
        auto const route = PV_ROUTES[route_index];
        auto client_end = Uandle::Invalid;
        auto server_end = Uandle::Invalid;
        if (auto const made =
                ours::channel_create(ours::ChannelCreateOptions::None, &client_end, &server_end);
            made != Status::Ok) {
            auto _ =
                ort::debug_line({"volume-manager: cannot make a channel: ", ours::to_string(made)});
            continue;
        }
        if (auto const connected = fsio::connect(route, server_end); connected != Status::Ok) {
            // The route leads nowhere: that device is absent.
            auto _ = ours::handle_close(client_end);
            continue;
        }
        // The probing client is the kept one: constructed in place, it
        // reads the header now and serves its server for the component's
        // life.
        auto &kept = *DEVICE_CLIENTS[route_index].init(client_end);
        auto header = volume::Header{};
        auto const found = read_pv_header(kept, header);
        if (found == Status::Ok) {
            scan.headers[scan.count] = header;
            scan.clients[scan.count] = &kept;
            scan.count += 1;
            continue;
        }
        // No PV header. A disk that names a GPT, the first of them, is the
        // one served as it is when no group forms: its client end stays
        // open. Any other device -- one that read badly, one that names no
        // partition table -- is not ours to serve, and its client end goes
        // with it.
        if (found == Status::NotFound && scan.plain == nullptr && names_gpt(kept)) {
            scan.plain = &kept;
            continue;
        }
        std::destroy_at(&kept);
    }
    return scan;
}

/// The plain disk's geometry, once: what the passthrough server answers
/// GetInfo with. A disk whose block is not the 512 bytes ours.block names
/// is refused here, as the client refuses it on a read.
auto disk_geometry(prot::block::Client &disk) -> ustl::Result<block_server::Geometry, Status> {
    auto const info = disk.get_info();
    if (info.is_err()) {
        return ustl::err(info.unwrap_err());
    }
    if (info->block_size != prot::block::BLOCK_SIZE) {
        return ustl::err(Status::NotSupported);
    }
    return ustl::ok(block_server::Geometry{.block_size = info->block_size, .blocks = info->blocks});
}

constexpr auto SLOTS = ioservice::Outgoing::MAX_CONNECTIONS + 2;

/// The CRTP self the server template asks for: the component's subclass
/// carries nothing of its own -- geometry and start are the library's.
struct Served final: volume::LvBlockServer<Served, 2> {
    using LvBlockServer::LvBlockServer;
};

constinit ustl::LazyInit<ioservice::Outgoing::Storage> OUTGOING_STORAGE;
constinit ustl::LazyInit<Served::Storage> SERVER_STORAGE;

/// The passthrough server's self, likewise.
struct ServedDisk final: volume::PassthroughBlockServer<ServedDisk, 2> {
    using PassthroughBlockServer::PassthroughBlockServer;
};

constinit ustl::LazyInit<ServedDisk::Storage> DISK_SERVER_STORAGE;
constinit std::array<loop::Slot, SLOTS> SLOT_STORAGE{};

/// Puts |server| on the outgoing directory as ours.block.Block and runs the
/// Loop, which does not return while the component lives. |kind| and |name|
/// are the one line's words that say what is answering.
template <typename Server>
auto serve(loop::Loop &loop, ioservice::Outgoing &outgoing, Uandle const directory_request,
           Server &server, std::string_view const kind, std::string_view const name) -> int {
    if (auto const status = outgoing.add_protocol(prot::block::BLOCK_NAME, server);
        status != Status::Ok) {
        auto _ = ort::debug_line(
            {"volume-manager: cannot serve its protocol: ", ours::to_string(status)});
        return 1;
    }
    if (auto const status = outgoing.serve(directory_request); status != Status::Ok) {
        auto _ = ort::debug_line(
            {"volume-manager: cannot serve its outgoing: ", ours::to_string(status)});
        return 1;
    }
    auto _ = ort::debug_line({"volume-manager: serving ", kind, name});
    auto _ = ort::debug_line(
        {"volume-manager: its Loop stopped: ", ours::to_string(loop.run(ours::INSTANT_INFINITE))});
    return 1;
}

} // namespace

auto main(int, char **) -> int {
    auto const directory_request =
        ddk::startup_handle(ours::HandleType::DirectoryRequest, "a DirectoryRequest handle");
    if (directory_request.is_err()) {
        return 1;
    }

    // The scan races the drivers' own boot: the root starts its children
    // one after another, and a driver's block protocol appears in its
    // outgoing only once its first rescan has claimed the disk. The scan
    // is redone until the group completes or the seconds run out -- the
    // bounded wait the nvme driver spins on its controller with -- and
    // each round's ends close before the pause, so a retry starts clean
    // and the drivers have the pause to free the places they held.
    auto group = volume::VolumeGroup{};
    auto found = scan();
    auto const started = ours::clock_get_monotonic();
    for (;;) {
        for (auto index = usize{0}; index < found.count; ++index) {
            auto const added = group.add_pv(found.headers[index]);
            found.joined[index] = added == Status::Ok;
            if (added != Status::Ok) {
                auto _ =
                    ort::debug_line({"volume-manager: a PV refused: ", ours::to_string(added)});
            }
        }
        if (group.is_complete()) {
            break;
        }
        auto const now = ours::clock_get_monotonic();
        if (now - started > 5'000'000) {
            break;
        }
        group = volume::VolumeGroup{};
        release_joined(found);
        release_plain(found);
        // The wait between rounds: a quarter-second of spins, wall-clock,
        // so the drivers behind the routes see a visitor and not a
        // hammer -- the devices answer at their own pace, and a resident
        // scanner that reads a device thousands of times a second is a
        // denial of service to whoever shares it.
        while (ours::clock_get_monotonic() - now < 250'000) {
            ort::spin_hint();
        }
        found = scan();
    }
    auto const has_group = group.is_complete();
    if (has_group) {
        // A group that formed needs no second way to a disk.
        release_plain(found);
    }

    // Without a group the plain disk is what is served, and its geometry is
    // asked once: a disk's size does not change under the one server that
    // speaks to it. Nothing to serve is an answer, not a failure -- the
    // routes to this component's protocol answer NotFound while it is gone,
    // and a later round's rescan would look again.
    auto geometry = block_server::Geometry{};
    if (!has_group) {
        if (found.plain == nullptr) {
            auto _ = ort::debug_line("volume-manager: no complete group, no plain disk; resident");
            auto _ = ours::handle_close(directory_request.unwrap());
            return 0;
        }
        auto const probed = disk_geometry(*found.plain);
        if (probed.is_err()) {
            auto _ = ort::debug_line({"volume-manager: the plain disk cannot be served: ",
                                      ours::to_string(probed.unwrap_err())});
            auto _ = ours::handle_close(directory_request.unwrap());
            return 0;
        }
        geometry = probed.unwrap();
    }

    // The machine: the port, the Loop, the outgoing, and the server over
    // the group's first LV or the plain disk, served as ours.block.Block.
    auto port = Uandle::Invalid;
    if (auto const status = ours::port_create(ours::PortCreateOptions::None, &port);
        status != Status::Ok) {
        auto _ =
            ort::debug_line({"volume-manager: cannot make its port: ", ours::to_string(status)});
        return 1;
    }
    loop::Loop loop(port, SLOT_STORAGE);
    auto &outgoing_storage = *OUTGOING_STORAGE.init();
    ioservice::Outgoing outgoing(outgoing_storage, loop);

    if (!has_group) {
        auto &disk_storage = *DISK_SERVER_STORAGE.init();
        ServedDisk disk_server(disk_storage, loop, *found.plain, geometry);
        return serve(loop, outgoing, directory_request.unwrap(), disk_server, "the disk as it is",
                     "");
    }

    auto &storage = *SERVER_STORAGE.init();

    // The PV clients, constructed on the scan's ends in the group's own
    // PV order: the mapping names them by index, and the server drives
    // them one call at a time. A PV index is the disk's word, bounded by
    // the codec and the group (volume::MAX_PVS), so the list is that long
    // and the span runs to the highest index that joined; an index no disk
    // answered for stays null, and the server answers NotFound for a run
    // that lands on it.
    std::array<prot::block::Client *, volume::MAX_PVS> pv_clients{};
    auto pv_length = usize{0};
    for (auto index = usize{0}; index < found.count; ++index) {
        if (!found.joined[index]) {
            continue;
        }
        auto const at = usize{found.headers[index].pv_index};
        pv_clients[at] = found.clients[index];
        pv_length = std::max(pv_length, at + 1);
    }
    auto const pv_span = std::span<prot::block::Client *const>{pv_clients}.first(pv_length);

    Served server(storage, loop, group, pv_span);
    server.set_lv(SERVED_LV);
    auto const &lv = group.lv(SERVED_LV);
    auto const name = std::string_view{reinterpret_cast<char const *>(lv.name.data())};
    return serve(loop, outgoing, directory_request.unwrap(), server, "LV ", name);
}
