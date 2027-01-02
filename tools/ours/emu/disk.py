"""Makes the raw disk images the block checks read.

    ./ours disk gpt <image> [<size-mib>]
        a GPT-partitioned disk, carrying what ours_gpt parses on a booted
        system: a protective MBR, a GPT header at LBA 1, the partition entry
        array at LBA 2 and one partition of the "ours filesystem" type with a
        formatted btreefs volume in it. The partition starts at LBA 2048,
        which keeps the write check's scratch LBA 1000 below it.

    ./ours disk volume-group <image> [<image2>]
        the disks the volume-manager's checks read. There is no partition
        table: the volume-manager scans whole devices, and the PV header at a
        device's first sectors, written twice (LBA 0-1 and 2-3), is the disk
        saying what it is. The header has extent 0 to itself, and the volumes'
        data is in extents 1 and 2. One image is a linear volume group of one
        physical volume (the boot check's disk); two are a volume group of
        two, with a striped volume across them beside the linear one (chunk 8
        sectors; the demo's cross-disk shape, DISK + NVME_DISK). The linear
        volume is "root": both data extents of the one physical volume, or the
        first of each of the two.
"""

from __future__ import annotations

import argparse
import uuid
import zlib
from pathlib import Path

LBA = 512
ENTRIES_LBA = 2
NUM_ENTRIES = 128
ENTRY_BYTES = 128
# The partition starts far enough past the table for anything to be added
# below it, and keeps the boot scripts' scratch LBA 1000 free.
PARTITION_FIRST_LBA = 2048
PARTITION_BLOCKS = 2048
# "ours filesystem", the type GUID ours_gpt names, in mixed-endian bytes.
OURS_FS_TYPE = uuid.UUID("5E3C4A9D-2B71-4F08-9A3D-6CE1F042B867").bytes_le
# What the booted check expects at the partition's first block.
MAGIC = b"BTREEFS"

# A physical volume image is 64 MiB: PARTITION_FIRST_LBA, then this many
# LBAs.
PV_BLOCKS = 131072 - 2048
# One extent: 1 MiB, the mapping's unit, in sectors.
EXTENT_SECTORS = 2048
# The first extent a volume may have, FIRST_DATA_EXTENT in volume.hpp: extent 0
# holds the header and its copy, and a write to a volume there destroys both.
FIRST_DATA_EXTENT = 1
# How many extents of a physical volume its volumes use.
DATA_EXTENTS = 2
# The metadata block: HEADER_SECTORS sectors, written twice.
HEADER_BYTES = 1024
HEADER_SECTORS = 2
# The striped LV's chunk, in sectors: 8, small enough that the round's
# checks walk the round-robin by hand.
CHUNK_SECTORS = 8


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def put32(raw: bytearray, offset: int, value: int) -> None:
    raw[offset : offset + 4] = value.to_bytes(4, "little")


def put64(raw: bytearray, offset: int, value: int) -> None:
    raw[offset : offset + 8] = value.to_bytes(8, "little")


def protective_mbr(first_usable_lba: int) -> bytearray:
    """LBA 0: one MBR entry of type 0xEE claiming the disk past its table."""
    raw = bytearray(LBA)
    # One partition entry: status 0, CHS addresses all a lie the legacy
    # readers accept, type 0xEE, the last sector of the disk.
    entry = bytearray(16)
    entry[4] = 0xEE
    put32(entry, 8, 1)
    put32(entry, 12, first_usable_lba - 1)
    raw[446:462] = entry
    raw[510:512] = b"\x55\xaa"
    return raw


def gpt_header(entries: bytearray, disk_blocks: int) -> bytearray:
    """LBA 1: the header, signed after the entry array's CRC goes in."""
    raw = bytearray(LBA)
    raw[0:8] = b"EFI PART"
    put32(raw, 8, 0x00010000)  # revision 1.0
    put32(raw, 12, 92)  # the header's own size, what its CRC covers
    put64(raw, 24, 1)  # MyLBA
    put64(raw, 32, disk_blocks - 1)  # AlternateLBA, the copy at the disk's end
    put64(raw, 40, PARTITION_FIRST_LBA)  # FirstUsableLBA
    # LastUsableLBA, before the backup table the alternate header sits over.
    put64(raw, 48, disk_blocks - 1 - 33)
    raw[56:72] = uuid.uuid4().bytes_le  # the disk's GUID, fresh each time
    put64(raw, 72, ENTRIES_LBA)
    put32(raw, 80, NUM_ENTRIES)
    put32(raw, 84, ENTRY_BYTES)
    put32(raw, 88, crc32(bytes(entries)))
    put32(raw, 16, crc32(bytes(raw[:92])))
    return raw


def entry_array() -> bytearray:
    """LBA 2 onwards: one used entry, the ours-fs partition, the rest free."""
    raw = bytearray(NUM_ENTRIES * ENTRY_BYTES)
    # A bytearray slice is a copy, not a view: the entry's fields are written
    # into |raw| itself, at entry 0's offsets.
    raw[0:16] = OURS_FS_TYPE
    raw[16:32] = uuid.uuid4().bytes_le  # the partition's own GUID
    put64(raw, 32, PARTITION_FIRST_LBA)
    put64(raw, 40, PARTITION_FIRST_LBA + PARTITION_BLOCKS - 1)
    name = "ours-fs".encode("utf-16-le")
    raw[56 : 56 + len(name)] = name
    return raw


def make_gpt_image(path: Path, size_mib: int) -> None:
    disk_blocks = size_mib * 1024 * 1024 // LBA
    if disk_blocks < PARTITION_FIRST_LBA + PARTITION_BLOCKS:
        raise ValueError(f"{size_mib} MiB is too small for the partition it holds")

    image = bytearray(disk_blocks * LBA)
    image[0:LBA] = protective_mbr(PARTITION_FIRST_LBA)
    # The array is made once and given to the header: a second call would
    # mint fresh GUIDs, and the CRC the header records would vouch for an
    # array that never lands on the disk.
    entries = entry_array()
    image[LBA : 2 * LBA] = gpt_header(entries, disk_blocks)
    image[2 * LBA : 2 * LBA + NUM_ENTRIES * ENTRY_BYTES] = entries
    # The partition carries a formatted copy-on-write btreefs volume: two
    # superblock slots (blocks 0 and 1, the generation and the CRC32 over
    # the slot's first 128 bytes with the CRC field zeroed), then the free
    # bitmap from block 2. The bytes follow ours_btreefs's format
    # (system/lib/ours.btreefs), so a boot finds the volume made and serves
    # it; zlib.crc32 is the IEEE CRC-32 the library's own codec computes.
    start = PARTITION_FIRST_LBA * LBA
    BLOCK = 4096
    volume_blocks = PARTITION_BLOCKS * LBA // BLOCK
    bitmap_blocks = (volume_blocks + BLOCK * 8 - 1) // (BLOCK * 8)
    super = bytearray(BLOCK)
    super[0 : len(MAGIC)] = MAGIC
    super[8:16] = (1).to_bytes(8, "little")  # the generation
    super[24:32] = volume_blocks.to_bytes(8, "little")
    super[48:56] = (2).to_bytes(8, "little")  # the bitmap, from block 2
    super[56:60] = bitmap_blocks.to_bytes(4, "little")
    super[64:72] = (1).to_bytes(8, "little")  # the next object id
    crc = zlib.crc32(bytes(super[:128])) & 0xFFFFFFFF
    super[16:20] = crc.to_bytes(4, "little")
    image[start : start + BLOCK] = super
    image[start + BLOCK : start + 2 * BLOCK] = super
    bits = bytearray(BLOCK)
    for block in range(2 + bitmap_blocks):
        bits[block // 8] |= 1 << (block % 8)
    for index in range(bitmap_blocks):
        at = start + (2 + index) * BLOCK
        image[at : at + BLOCK] = bits if index == 0 else bytearray(BLOCK)

    path.write_bytes(image)
    print(
        f"disk gpt: {path}, {disk_blocks} blocks, "
        f"ours-fs at LBA {PARTITION_FIRST_LBA}-{PARTITION_FIRST_LBA + PARTITION_BLOCKS - 1}"
    )


def pv_header_bytes(pv_index: int, pv_uuid: bytes, lv_count: int, sector_count: int,
                    segments: list[tuple]) -> bytes:
    """The PV header, the wire form system/lib/volume's codec reads: the
    fields little-endian, the LV slots and segments at their offsets, the
    CRC over the whole block with its own field zero."""
    raw = bytearray(HEADER_BYTES)
    raw[0:8] = b"OURSPV\0\0"
    put32(raw, 8, 1)
    raw[12:28] = pv_uuid
    # The VG's uuid is the group's: shared by every PV, or the assembler
    # reads each disk as its own group and refuses the second.
    raw[28:44] = uuid.UUID("0F14E7A2-88C1-4B6D-9A3E-52C7D1B04A19").bytes
    raw[44:44 + 3] = b"vg0"
    put32(raw, 60, EXTENT_SECTORS)
    put32(raw, 64, pv_index)
    put32(raw, 68, FIRST_DATA_EXTENT + DATA_EXTENTS)  # the header's extent counts
    put32(raw, 72, lv_count)
    put32(raw, 76, len(segments))

    def put_lv(slot: int, name: bytes, kind: int, chunk: int, stripes: int, sectors: int) -> None:
        at = 80 + slot * 40
        raw[at : at + len(name)] = name
        put32(raw, at + 16, kind)
        put32(raw, at + 20, chunk)
        put32(raw, at + 24, stripes)
        put64(raw, at + 28, sectors)

    if lv_count == 1:
        put_lv(0, b"root", 0, 0, 0, sector_count)
    else:
        put_lv(0, b"root", 0, 0, 0, sector_count)
        put_lv(1, b"st", 1, CHUNK_SECTORS, 2, sector_count)

    for index, segment in enumerate(segments):
        lv, pv, role, logical, physical, count = segment
        at = 80 + 4 * 40 + index * 20
        put32(raw, at, lv | (pv << 16))
        put32(raw, at + 4, role)
        put32(raw, at + 8, logical)
        put32(raw, at + 12, physical)
        put32(raw, at + 16, count)

    # The CRC over the whole block with its own field zero -- the field
    # is still zero here -- which is the decode's form; the shorter
    # range's CRC is a different number and the decode refuses it.
    put32(raw, HEADER_BYTES - 4, crc32(bytes(raw)))
    return bytes(raw)


def make_pv_image(path: Path, pv_index: int, two_legged: bool) -> None:
    """Writes |path|: the PV header's two copies in the device's first
    sectors."""
    total_blocks = PARTITION_FIRST_LBA + PV_BLOCKS
    image = bytearray(total_blocks * LBA)

    # The LV's shape: one linear LV spanning both PVs' extents, and -- for
    # the two-legged VG -- a striped one over the same extents.
    extent_sectors = EXTENT_SECTORS
    if two_legged:
        lv_count, sector_count = 2, 2 * extent_sectors
        # PV |pv_index| carries the linear piece at logical extent
        # |pv_index| (the first data extent), and the stripe leg |pv_index|
        # (the second).
        segments = [
            (0, pv_index, 0, pv_index, FIRST_DATA_EXTENT, 1),
            (1, pv_index, 1, pv_index, FIRST_DATA_EXTENT + 1, 1),
        ]
    else:
        lv_count, sector_count = 1, 2 * extent_sectors
        segments = [(0, pv_index, 0, pv_index * 2, FIRST_DATA_EXTENT, DATA_EXTENTS)]

    header = pv_header_bytes(pv_index, uuid.uuid4().bytes, lv_count, sector_count, segments)
    # At LBA 0 and 2: the volume-manager routes whole devices and never
    # walks a partition table, which the header's extents would collide with.
    image[0:HEADER_BYTES] = header
    image[HEADER_SECTORS * LBA : HEADER_SECTORS * LBA + HEADER_BYTES] = header

    path.write_bytes(image)
    print(f"disk volume-group: {path}, PV {pv_index}, "
          f"{'striped of two' if two_legged else 'linear'}, "
          f"LV extents at LBAs {FIRST_DATA_EXTENT * EXTENT_SECTORS}+")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    kinds = parser.add_subparsers(dest="kind", required=True)
    gpt = kinds.add_parser("gpt", help="a GPT disk with one btreefs partition")
    gpt.add_argument("image", type=Path, help="the raw file to write")
    gpt.add_argument("size_mib", nargs="?", type=int, default=64)
    group = kinds.add_parser("vg", aliases=["volume-group"], help="one or two physical volumes")
    group.add_argument("images", type=Path, nargs="+", metavar="image", help="one or two raw files to write")
    args = parser.parse_args(argv)

    if args.kind == "gpt":
        try:
            make_gpt_image(args.image, args.size_mib)
        except ValueError as error:
            gpt.error(str(error))
    else:
        if len(args.images) > 2:
            group.error("a volume group here has one or two images")
        for index, image in enumerate(args.images):
            make_pv_image(image, index, two_legged=len(args.images) == 2)
    return 0
