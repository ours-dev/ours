#!/usr/bin/env python3
"""Adds a block device to a running QEMU machine through its QMP socket --
the host side of the PCI hot-plug demo (the PCI hot-plug round, step 4).

The guest's resident drivers see nothing on their own: firmware assigns
BARs at boot only, so a device that arrives later carries no base address,
and it is the guest's rescan (pci-rescan) that sizes, assigns, enables and
publishes it. This script only makes QEMU present the function on the bus.

Start QEMU with QMP=<path> (`./ours qemu`), then:

    ./ours emu add-disk --qmp <path> add <image> [--kind nvme|virtio]
    ./ours emu add-disk --qmp <path> list
    ./ours emu add-disk --qmp <path> del <id>

`add` attaches the raw file |image| behind a drive backend named after the
device's id (ours-hotN, N the lowest free number) and a device of --kind:
nvme (QEMU's NVMe controller, the disk's serial ours-hot) or virtio
(virtio-blk-pci). The id is printed; `del` takes it back -- which needs the
guest's ACPI eject to actually remove the function, and the guest has no
AML interpreter, so a del reports what QEMU did and the round documents the
removal direction as not done. `list` says what QEMU holds.

The machine's own disks carry ids d0 (virtio) and nvme0 (NVMe) from
`./ours qemu`; the demo's never collide with those.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from ours.emu.qmp import Qmp, QmpError


# What the drive backend of a hot-plugged disk is called: this and the disk's id.
NODE = "node-"


def disk_id(drive: dict) -> str:
    """What `del` calls the disk |drive| of query-block. Its "device" is the
    name -drive gives; a disk of blockdev-add has none there and is known by
    its node."""
    node = (drive.get("inserted") or {}).get("node-name", "")
    return drive.get("device") or node[len(NODE):]


def lowest_free(held: set[str]) -> int:
    number = 0
    while f"ours-hot{number}" in held:
        number += 1
    return number


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--qmp", required=True, help="the QMP socket's path")
    sub = parser.add_subparsers(dest="action", required=True)

    p_add = sub.add_parser("add", help="attach a block device")
    p_add.add_argument("image", help="the raw file to back the device with")
    p_add.add_argument("--kind", choices=["nvme", "virtio"], default="nvme")
    p_add.add_argument("--bus", default=None,
                       help="the bus to plug into, e.g. a pcie-root-port's id; default: "
                            "QEMU's own choice, which a q35 machine refuses (its root "
                            "bus takes no hotplug)")

    sub.add_parser("list", help="what QEMU holds")

    p_del = sub.add_parser("del", help="take a device back (see the round's note)")
    p_del.add_argument("id")

    args = parser.parse_args(argv)
    qmp = None
    try:
        qmp = Qmp(args.qmp)
        if args.action == "list":
            drives = qmp.command("query-block")
            for drive in drives:
                inserted = drive.get("inserted") or {}
                print(f"{disk_id(drive)}: {inserted.get('file', 'no medium')}")
            return 0

        if args.action == "del":
            # The del — device_del — asks the guest's ACPI to eject the
            # function. A guest with no AML interpreter never answers, and
            # QEMU holds the device until it does; the round documents the
            # removal direction as not done, and this reports that state
            # rather than pretending the device left.
            qmp.command("device_del", id=args.id)
            print(f"ours: {args.id}: QEMU has asked the guest's ACPI to eject it; "
                  "this guest has no AML interpreter, so the device stays "
                  "until the machine ends. The removal direction is not "
                  "done this round (see the round's records).")
            return 0

        # add: the drive backend, then the device of the kind asked. The
        # virtio device keeps its legacy I/O BAR: QEMU drops it on a PCIe
        # link by default (disable-legacy on), and the guest's driver runs
        # the legacy interface.
        image = Path(args.image).resolve()
        if not image.is_file():
            raise SystemExit(f"qmp: {image} is not a file")
        # The nodes and not the disks: an add whose device was refused leaves
        # its node behind, and QEMU takes a node's name once.
        held = {node["node-name"][len(NODE):] for node in qmp.command("query-named-block-nodes")}
        identifier = f"ours-hot{lowest_free(held)}"
        bus = {"bus": args.bus} if args.bus else {}
        # QMP's names carry hyphens, which a Python keyword cannot.
        qmp.command("blockdev-add", driver="raw",
                    file={"driver": "file", "filename": str(image)},
                    **{"node-name": NODE + identifier, "read-only": False})
        if args.kind == "nvme":
            qmp.command("device_add", driver="nvme", id=identifier, drive=NODE + identifier,
                        serial="ours-hot", **bus)
        else:
            qmp.command("device_add", driver="virtio-blk-pci", id=identifier,
                        drive=NODE + identifier, **bus, **{"disable-legacy": "off"})
        print(identifier)
        return 0
    except QmpError as error:
        raise SystemExit(f"qmp: {error}") from None
    finally:
        if qmp:
            qmp.close()

