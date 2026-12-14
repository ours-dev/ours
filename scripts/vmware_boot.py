#!/usr/bin/env python3
"""Start the same EFI volume qemu_boot.py builds, as a VMware guest.

The disk is that script's FAT ESP: GRUB as BOOTX64.EFI, the phys bootshim,
and the image .obi. COM1 is redirected to a file. There is no second boot
protocol and no VMware-specific kernel.

Exit 0 only when vmrun has started the guest. When vmrun is missing, Fusion
will not start, or this host cannot run an x86_64 guest, the command and
its output are printed and the process exits 2. A QEMU boot is not a
substitute.
"""

from __future__ import annotations

import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

import qemu_boot

ROOT = qemu_boot.ROOT
VMRUN_CANDIDATES = (
    "vmrun",
    "/Applications/VMware Fusion.app/Contents/Library/vmrun",
    "/Applications/VMware Fusion.app/Contents/Public/vmrun",
)


def find_vmrun() -> Path | None:
    for candidate in VMRUN_CANDIDATES:
        found = shutil.which(candidate) if "/" not in candidate else candidate
        if found and Path(found).is_file():
            return Path(found)
    return None


def tool_env() -> dict[str, str]:
    env = dict(os.environ)
    env["DYLD_FALLBACK_LIBRARY_PATH"] = (
        f"{ROOT}/prebuilt/qemu/lib:{ROOT}/prebuilt/grub/lib")
    env["PATH"] = f"{ROOT}/prebuilt/grub/bin:{env.get('PATH', '')}"
    return env


def write_vmx(path: Path, esp_img: Path, serial_log: Path) -> None:
    """An EFI guest whose only disk is the ESP and whose COM1 is a file."""
    path.write_text(
        "\n".join([
            '.encoding = "UTF-8"',
            'config.version = "8"',
            'virtualHW.version = "20"',
            'firmware = "efi"',
            'guestOS = "other-64"',
            'memsize = "512"',
            'numvcpus = "1"',
            'vhv.enable = "FALSE"',
            f'sata0:0.fileName = "{esp_img}"',
            'sata0:0.present = "TRUE"',
            'sata0:0.deviceType = "raw-disk"',
            'sata0.present = "TRUE"',
            "sata0:0.mode = \"independent-nonpersistent\"",
            'serial0.present = "TRUE"',
            'serial0.fileType = "file"',
            f'serial0.fileName = "{serial_log}"',
            'serial0.yieldOnMsrRead = "TRUE"',
            'ethernet0.present = "FALSE"',
            'usb.present = "FALSE"',
            'sound.present = "FALSE"',
            'floppy0.present = "FALSE"',
            'tools.syncTime = "FALSE"',
            "",
        ])
    )


def main() -> int:
    out = Path(os.environ.get("OUT") or ROOT / "out/bringup.x86")
    image = Path(os.environ.get("IMAGE") or out / "kernel.dev.obi")
    work = Path(os.environ.get("WORK") or out / "vmware-boot")
    serial_log = Path(os.environ.get("SERIAL") or work / "com1.log")
    shim = out / ("kernel.phys_x86.phys.dbg_0/obj/kernel/arch/x86/phys/"
                  "bootshim/bootshim")
    if not shim.is_file():
        qemu_boot.die(f"missing shim: {shim}")
    if not image.is_file():
        qemu_boot.die(f"missing image: {image}")

    # build_esp removes `work` first, so the serial path has to be recreated
    # after the ESP exists.
    esp_img = qemu_boot.build_esp(work, shim, image, tool_env())
    serial_log.parent.mkdir(parents=True, exist_ok=True)
    copied = work / "esp" / "boot" / "image.obi"
    image_sha = qemu_boot.digest(image)
    disk_sha = qemu_boot.digest(copied)
    # stderr, so a redirected launch log keeps the image identity ahead of
    # vmrun's failure. stdout is block-buffered when it is not a terminal.
    print(f"vmware-boot: image {image}", file=sys.stderr)
    print(f"vmware-boot: sha256 {image_sha}", file=sys.stderr)
    print(f"vmware-boot: esp copy {copied}", file=sys.stderr)
    print(f"vmware-boot: esp sha256 {disk_sha}", file=sys.stderr)
    if image_sha != disk_sha:
        qemu_boot.die("ESP copy digest differs from the image")
    print(f"vmware-boot: host {platform.machine()}", file=sys.stderr)

    vmrun = find_vmrun()
    vmx = work / "guest.vmx"
    command = ["vmrun", "-T", "fusion", "start", str(vmx), "nogui"]
    if vmrun is None:
        print("vmware-boot: command:", " ".join(command), file=sys.stderr)
        print("vmware-boot: vmrun: command not found", file=sys.stderr)
        print("vmware-boot: looked in:", ", ".join(VMRUN_CANDIDATES),
              file=sys.stderr)
        print(f"vmware-boot: host {platform.machine()} has no VMware Fusion "
              "vmrun, so an x86_64 guest was not started", file=sys.stderr)
        return 2

    write_vmx(vmx, esp_img, serial_log)
    command[0] = str(vmrun)
    print("vmware-boot: command:", " ".join(command), file=sys.stderr)
    started = subprocess.run(command, capture_output=True, text=True)
    sys.stderr.write(started.stdout)
    sys.stderr.write(started.stderr)
    if started.returncode != 0:
        print(f"vmware-boot: vmrun exited {started.returncode}", file=sys.stderr)
        return 2
    print(f"vmware-boot: serial {serial_log}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
