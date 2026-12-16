/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef VOLUME_PASSTHROUGH_SERVER_HPP
#define VOLUME_PASSTHROUGH_SERVER_HPP 1

#include <array>
#include <span>

#include <block_server/block_server.hpp>
#include <ours/status.hpp>
#include <ours/types.hpp>
#include <prot/block.hpp>
#include <prot/block_client.hpp>

/// One disk served as it is: the same ours.block.Block the device driver
/// speaks, whose every request goes to that driver unchanged -- the LBAs
/// are the disk's own, and so is the geometry. It is the volume manager's
/// answer for a disk that carries no PV header: the filesystem's only route
/// to a disk runs through the volume manager, so a disk that is not part of
/// a volume group has to come out of it the way it went in, partition table
/// and all, and the filesystem finds its partition there as it would on the
/// driver's own protocol.
///
/// The disk is the caller's connection, driven one call at a time as the LV
/// server's PVs are (the tag depth is 1, and the server runs on the Loop's
/// thread). A Read's blocks are read into the server's own buffer and
/// completed from it; a Write's blocks go straight from the request.
namespace volume {

template <typename Self, usize MaxClients>
class PassthroughBlockServer: public block_server::BlockServer<Self, MaxClients, 1> {
  public:
    using Base = block_server::BlockServer<Self, MaxClients, 1>;
    using Storage = typename Base::Storage;

    /// |geometry| is what the disk's own GetInfo answered, taken once by the
    /// caller: a disk's size does not change under a server that is the only
    /// one speaking to it.
    PassthroughBlockServer(Storage &storage, loop::Loop &loop, prot::block::Client &disk,
                           block_server::Geometry const geometry)
        : Base(storage, loop), m_disk(disk), m_geometry(geometry) {}

    /// The disk's own geometry.
    [[nodiscard]]
    auto geometry() const -> block_server::Geometry {
        return m_geometry;
    }

    /// The library's hand-off: the parked request is one call on the disk,
    /// completed when the disk answers. A request past the disk's end is
    /// refused here, not left to the driver: the answer must not depend on
    /// which driver is behind the connection.
    auto start(usize const index, std::span<u8 const> const data) -> ours::Status {
        auto const &parked = this->slot(index);
        if (parked.lba > m_geometry.blocks || parked.count > m_geometry.blocks - parked.lba) {
            return ours::Status::InvArgs;
        }
        if (parked.op == block_server::Op::Write) {
            if (auto const status = m_disk.write(parked.lba, data); status != ours::Status::Ok) {
                return status;
            }
            Base::complete(index, ours::Status::Ok);
            return ours::Status::Ok;
        }
        auto const bytes = usize{parked.count} * prot::block::BLOCK_SIZE;
        auto const into = std::span{m_buffer}.first(bytes);
        if (auto const status = m_disk.read(parked.lba, parked.count, into);
            status != ours::Status::Ok) {
            return status;
        }
        Base::complete(index, ours::Status::Ok, into);
        return ours::Status::Ok;
    }

  private:
    prot::block::Client &m_disk;
    block_server::Geometry m_geometry;
    std::array<u8, prot::block::MAX_READ_BLOCKS * prot::block::BLOCK_SIZE> m_buffer{};
};

} // namespace volume
#endif // #ifndef VOLUME_PASSTHROUGH_SERVER_HPP
