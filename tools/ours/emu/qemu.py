#!/usr/bin/env python3
"""Boot an ours kernel image under QEMU via GRUB.

QEMU's own -kernel implements Multiboot 1 only, and the phys bootshim carries a
Multiboot2 header (0xE85250D6), so it has to come up through GRUB the same way
it does on real hardware -- which is also what the design calls for:
GRUB (Multiboot2) -> bootshim -> physload -> kernel.

QEMU and the GRUB tools live in prebuilt/ (Homebrew bottles, extracted, never
installed). Their dylibs record absolute /opt/homebrew paths that do not exist
here; DYLD_FALLBACK_LIBRARY_PATH is what dyld consults when a recorded path is
missing, so pointing it at the extracted lib/ resolves them without rewriting a
single install_name.

Environment:
    OUT     build directory (default: out/bringup.x86)
    IMAGE   .obi to boot (default: $OUT/kernel.dev.obi)
    SHIM    the phys boot shim GRUB loads first (default: where the build puts
            it under $OUT); a GitHub Release ships it beside the images
    WORK    scratch directory for the ESP (default: /tmp/ours-boot)
    SMP     CPU count (default: 4; 8 under NUMA)
    MEM     megabytes (default: 512; 1024 under NUMA; just under 1 GiB,
            divided evenly between the nodes that hold memory, for a
            generated machine)
    CPU     QEMU cpu model (default: Nehalem)
    NUMA    a node count: 0 for a uniform machine, 1 for the designed
            four-node topology described below, and n >= 2 for n generated
            nodes. A generated machine exists to go past what the kernel can
            represent -- MAX_NODES is 32, so NUMA=33 is the smallest machine
            whose firmware names a proximity domain the kernel has to leave
            behind, and the only way to run the truncation paths in
            //kernel/arch/x86/mm/srat.cpp. It also declares no distances, so
            its firmware has an SRAT and no SLIT unless SLIT=1: the common
            shape on real hardware, and the one NUMA=1 cannot produce.
    MEMLESS how many of a generated machine's nodes, counted from the last,
            hold CPUs and no memory (NUMA=n, n >= 2, and fewer than n). The
            CPUs are then dealt out in blocks over every node instead of one
            each to the first, so that the memoryless ones have some: firmware
            that puts a CPU on a proximity domain with no memory is the shape
            CpuNodeMap::seed() in //kernel/mm/cpu_node_map.cpp
            has to refuse, and nothing else here produces it. SMP must be at
            least NUMA.
    SOCKETS how many sockets the CPUs are dealt out over. A socket whose number
            of CPUs is not a power of two leaves a gap in the APIC ids, so
            SMP=6 SOCKETS=2 has the ids 0, 1, 2, 4, 5 and 6: the machine whose
            CPU numbers are not its APIC ids.
    SLIT    1 to give a generated machine distances -- 20 between any two
            nodes -- so that its firmware carries a SLIT as well as an SRAT.
            NUMA=33 SLIT=1 declares more localities than MAX_NODES, which is
            what runs the clamp in //kernel/arch/x86/mm/srat.cpp.
    REBOOT  1 to let a guest reset reboot the machine instead of ending QEMU
            (-no-reboot is passed otherwise); a panic crash record is only
            read by the boot after a reset
    DISK    a raw file to attach as a virtio-blk disk (default: none, and the
            machine has no such device). The guest finds a PCI function with
            vendor id 0x1af4 and an interrupt of its own, which is what a
            user-space block driver and the device interrupt tests need. The
            file is opened with snapshot=on: writes go to a temporary overlay
            that goes away with the machine and the file is never changed, so
            the dbg and rel images `./ours test` starts side by side can use one
            file (two machines cannot both hold a raw file for writing)
    GUI     1 to open a window on the machine's screen, so that the host's keyboard,
            typed into the window, is the guest's PS/2 keyboard. The kernel draws
            nothing: what it and the shell print stays on this terminal, which is
            also still the serial console
    QMP     a path: serve the QEMU Machine Protocol on a Unix socket there,
            so a host script can add and query devices while the machine
            runs (`./ours emu add-disk`). Without it QEMU serves no QMP;
            `./ours emu start` names one itself.

Anything after the options is forwarded to QEMU untouched, which is how
`./ours debug` adds -S -gdb.
"""

from __future__ import annotations

from ours import ROOT
import dataclasses
import datetime
import hashlib
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

from ours.emu import instances as emu_instances


# Where the build puts the phys boot shim, relative to the build directory: GRUB
# loads it as the Multiboot2 kernel and it loads the image. `./ours ci`
# publishes it from here too, so a release carries what booting needs.
SHIM = "kernel.phys_x86.phys.dbg_0/obj/kernel/arch/x86/phys/bootshim/bootshim"

# The layout NUMA=1 builds, kept from //.legacy/ours-dev/scripts/shell/runvm.sh
# because its distance matrix is deliberately not uniform -- a kernel that only
# ever sees 10/20 distances never exercises the fallback ordering:
#
#   node 0 (cpu 0-1) --10-- node 1 (cpu 2-3)
#      |  \                     |
#      20    \30            20  |
#      |        \  30           |
#   node 2 (cpu 4-6) --10-- node 3 (cpu 7)
NUMA_NODES = [(0, "0-1"), (1, "2-3"), (2, "4-6"), (3, "7")]
NUMA_DISTANCES = [
    (0, 1, 10), (1, 0, 10), (2, 3, 10), (3, 2, 10),
    (0, 2, 20), (2, 0, 20), (1, 3, 20), (3, 1, 20),
    (0, 3, 30), (3, 0, 30), (1, 2, 30), (2, 1, 30),
]

GRUB_CFG = """set timeout=0
set default=0
terminal_output console
menuentry "ours" {
    multiboot2 /boot/bootshim
    module2 /boot/image.obi
    boot
}
"""

# grub-mkimage, not grub-mkrescue. mkrescue insists on data files (unicode.pf2,
# locales) under the pkgdatadir it was compiled with -- /opt/homebrew/... -- and
# there is no env var to redirect it. mkimage takes -d for the modules and needs
# nothing else, and the font is only for the graphical menu we do not use.
GRUB_MODULES = [
    "normal", "multiboot2", "configfile", "echo", "test", "part_gpt",
    "part_msdos", "fat", "iso9660", "serial", "terminal", "ls", "minicmd",
]


def die(message: str) -> "typing.NoReturn":  # noqa: F821
    sys.exit(f"qemu-boot: {message}")


# What a Linux host installs: the distribution's QEMU, firmware and GRUB.
LINUX_PACKAGES = ("qemu-system-x86 ovmf grub-common grub-efi-amd64-bin mtools")


@dataclasses.dataclass(frozen=True)
class HostTools:
    """QEMU, the UEFI firmware and GRUB of the machine this runs on."""

    qemu: Path
    firmware_code: Path
    firmware_vars: Path
    grub_mkimage: str
    grub_modules: Path  # of GRUB's x86_64-efi platform
    path: str = ""      # searched before PATH
    libraries: str = "" # where dyld finds what the bottles record elsewhere

    def environ(self, base: dict[str, str] | None = None) -> dict[str, str]:
        """|base|, or this process's environment, able to run these tools."""
        env = dict(os.environ if base is None else base)
        if self.path:
            env["PATH"] = f"{self.path}:{env.get('PATH', '')}"
        if self.libraries:
            env["DYLD_FALLBACK_LIBRARY_PATH"] = self.libraries
        return env

    def require(self, exists=Path.exists) -> None:
        """Stops, saying how to get it, when a file of these is not there."""
        for needed in (self.qemu, self.firmware_code, self.firmware_vars, self.grub_modules):
            if not exists(needed):
                how = (f"apt-get install {LINUX_PACKAGES}" if str(needed).startswith("/usr/")
                       else "./ours setup prebuilt")
                die(f"missing {needed}; get it with: {how}")


def host_tools(system: str | None = None, root: Path = ROOT) -> HostTools:
    system = system or platform.system()
    if system == "Darwin":
        # Homebrew bottles, extracted into prebuilt/ and never installed.
        prebuilt = root / "prebuilt"
        firmware = prebuilt / "qemu/share/qemu"
        return HostTools(
            qemu=prebuilt / "qemu/bin/qemu-system-x86_64",
            firmware_code=firmware / "edk2-x86_64-code.fd",
            firmware_vars=firmware / "edk2-i386-vars.fd",
            grub_mkimage="x86_64-elf-grub-mkimage",
            grub_modules=prebuilt / "grub/lib/x86_64-elf/grub/x86_64-efi",
            path=f"{prebuilt}/grub/bin",
            libraries=f"{prebuilt}/qemu/lib:{prebuilt}/grub/lib")
    if system == "Linux":
        return HostTools(
            qemu=Path("/usr/bin/qemu-system-x86_64"),
            firmware_code=Path("/usr/share/OVMF/OVMF_CODE_4M.fd"),
            firmware_vars=Path("/usr/share/OVMF/OVMF_VARS_4M.fd"),
            grub_mkimage="grub-mkimage",
            grub_modules=Path("/usr/lib/grub/x86_64-efi"))
    die(f"no QEMU and GRUB are known for {system}")


def digest(path: Path) -> str:
    with open(path, "rb") as fd:
        return hashlib.sha256(fd.read()).hexdigest()


def identify(label: str, path: Path, sha: str) -> None:
    """Print which bytes this boot is actually running.

    This exists because of a whole wasted investigation. `out/` is shared with
    every other session working in this worktree, and a run of
    `IMAGE=out/bringup.x86/kernel.dev.obi ./ours qemu` says nothing about
    which build of that name it got. A fault was chased as "intermittent"
    across six control runs and fourteen reproduction attempts before it turned
    out to be deterministic and already fixed: half those boots had silently
    picked up someone else's rebuild. A log that does not name its own image
    cannot be compared against another log, and no amount of care at the
    keyboard fixes that -- the identity has to be in the log.

    The digest is the part that matters. mtime alone would not have caught it:
    a rebuild that produces identical bytes moves the mtime, and two different
    builds can land in the same second.
    """
    stamp = datetime.datetime.fromtimestamp(path.stat().st_mtime)
    print(f"qemu-boot: {label} {path}", file=sys.stderr)
    print(f"qemu-boot:   {path.stat().st_size} bytes, built {stamp:%Y-%m-%d %H:%M:%S}, "
          f"sha256 {sha[:16]}", file=sys.stderr)


def build_esp(work: Path, shim: Path, image: Path, env: dict[str, str]) -> Path:
    """Assemble a bootable FAT image and return its path."""
    if work.exists():
        shutil.rmtree(work)
    esp = work / "esp"
    (esp / "EFI" / "BOOT").mkdir(parents=True)
    (esp / "boot" / "grub").mkdir(parents=True)

    shutil.copy2(shim, esp / "boot" / "bootshim")
    shutil.copy2(image, esp / "boot" / "image.obi")

    # The identity is taken from the copy, not from the source, and then
    # checked back against the source: a concurrent `ninja` rewriting the .obi
    # mid-copy would otherwise hand us a torn image and a digest that describes
    # neither half of it. Better to refuse than to boot something no log can
    # name.
    copied = digest(esp / "boot" / "image.obi")
    if copied != digest(image):
        die(f"{image} changed while it was being copied -- another build is "
            "writing it; wait for that build to finish and run this again")
    identify("booting", image, copied)
    identify("via shim", shim, digest(esp / "boot" / "bootshim"))
    (esp / "boot" / "grub" / "grub.cfg").write_text(GRUB_CFG)

    tools = host_tools()
    mkimage = subprocess.run(
        [tools.grub_mkimage, "-d", str(tools.grub_modules), "-O", "x86_64-efi",
         "-p", "/boot/grub", "-o", str(esp / "EFI/BOOT/BOOTX64.EFI")] + GRUB_MODULES,
        env=env, capture_output=True, text=True,
    )
    if mkimage.returncode != 0:
        sys.stderr.write(mkimage.stdout + mkimage.stderr)
        die("grub-mkimage failed")

    # A bare FAT volume is enough: the firmware looks for /EFI/BOOT/BOOTX64.EFI
    # on any FAT partition, and a whole-disk FAT with no partition table
    # qualifies.
    esp_img = work / "esp.img"
    with open(esp_img, "wb") as fd:
        fd.truncate(64 * 1024 * 1024)
    mtools = dict(env, MTOOLS_SKIP_CHECK="1")
    subprocess.run(["mformat", "-i", str(esp_img), "-F", "-v", "OURS", "::"],
                   env=mtools, check=True)
    subprocess.run(["mcopy", "-i", str(esp_img), "-s",
                    str(esp / "EFI"), str(esp / "boot"), "::"],
                   env=mtools, check=True)
    return esp_img


def disk_args(disk: str) -> list[str]:
    """The QEMU arguments that attach the raw file |disk| as a virtio-blk disk.

    snapshot=on is not a convenience: `./ours test` starts two machines at once,
    and without it the second one dies on QEMU's write lock on the file."""
    path = Path(disk).resolve()
    if not path.is_file():
        die(f"DISK={disk} is not a file")
    # A comma in a QEMU option value is written twice.
    name = str(path).replace(",", ",,")
    return ["-drive", f"file={name},if=none,id=d0,format=raw,snapshot=on",
            "-device", "virtio-blk-pci,drive=d0"]


def nvme_args(nvme_disk: str) -> list[str]:
    """The QEMU arguments that attach the raw file |nvme_disk| behind QEMU's
    NVMe controller, as the second block peripheral (the driver polls its
    completion queue; the device's interrupt pin is never unmasked)."""
    path = Path(nvme_disk).resolve()
    if not path.is_file():
        die(f"NVME_DISK={nvme_disk} is not a file")
    name = str(path).replace(",", ",,")
    return ["-drive", f"file={name},if=none,id=nvme0,format=raw,snapshot=on",
            "-device", "nvme,drive=nvme0,serial=ours0"]


def cpu_blocks(smp: int, nodes: int) -> list[str]:
    """|smp| CPUs dealt out in contiguous blocks over |nodes| nodes, the first
    smp % nodes of them taking one more, as QEMU's cpus= lists. Needs
    smp >= nodes, so that no block is empty."""
    per, extra = divmod(smp, nodes)
    blocks = []
    first = 0
    for node in range(nodes):
        count = per + (1 if node < extra else 0)
        blocks.append(str(first) if count == 1 else f"{first}-{first + count - 1}")
        first += count
    return blocks


def smp_arg(smp: int, sockets: int) -> str:
    """QEMU's -smp for |smp| CPUs in |sockets| equal sockets."""
    if sockets == 1:
        return str(smp)
    if sockets < 1 or smp % sockets:
        die(f"SOCKETS={sockets} does not divide the {smp} CPUs")
    return f"{smp},sockets={sockets},cores={smp // sockets},threads=1"


def numa_args(mem: int, nodes: int, smp: int, designed: bool, memless: int = 0,
              slit: bool = False) -> list[str]:
    memory_nodes = nodes - memless
    node_mem, remainder = divmod(mem, memory_nodes)
    if remainder:
        die(f"MEM={mem} does not divide into {memory_nodes} NUMA nodes"
            + (" that hold memory" if memless else ""))

    args = []
    # Every node that holds memory needs its own backend object: with -numa
    # node,mem=... QEMU only splits the -m total, and it has been deprecated
    # for exactly the reason it matters here -- a backend is what gives the
    # guest a real ACPI SRAT entry. A node given none is memoryless, which
    # QEMU allows as long as the node ids stay contiguous.
    for node in range(memory_nodes):
        args += ["-object", f"memory-backend-ram,size={node_mem}M,id=m{node}"]

    # The designed machine splits its eight CPUs 2/2/3/1 to match the diagram
    # above. A generated one gives the first nodes one CPU each and leaves the
    # rest memory-only, which is legal and is what a machine with far more
    # proximity domains than CPUs looks like -- and it keeps every CPU's domain
    # inside MAX_NODES, so what a NUMA=33 boot truncates is memory, not CPUs.
    #
    # With MEMLESS the CPUs go in blocks over every node instead, because the
    # point is a memoryless node that has CPUs.
    if designed:
        layout = NUMA_NODES
    elif memless:
        layout = list(enumerate(cpu_blocks(smp, nodes)))
    else:
        layout = [(node, str(node) if node < smp else "") for node in range(nodes)]
    for node, cpus in layout:
        cpu_arg = f",cpus={cpus}" if cpus else ""
        memdev_arg = f",memdev=m{node}" if node < memory_nodes else ""
        args += ["-numa", f"node,nodeid={node}{cpu_arg}{memdev_arg}"]

    # The designed machine's matrix spells out both directions: QEMU mirrors a
    # single direction on its own, but saying it twice keeps the matrix
    # readable next to the diagram above. A generated machine is given none
    # unless |slit|, and QEMU then builds no
    # SLIT at all: its firmware names the proximity domains and not their
    # distances, which is the common shape on real hardware and one NUMA=1
    # cannot produce. With |slit| every pair is 20, one direction each: QEMU
    # wants each pair given at least once, mirrors it, and refuses a matrix
    # with a pair missing.
    if designed:
        for src, dst, val in NUMA_DISTANCES:
            args += ["-numa", f"dist,src={src},dst={dst},val={val}"]
    elif slit:
        for src in range(nodes):
            for dst in range(src + 1, nodes):
                args += ["-numa", f"dist,src={src},dst={dst},val=20"]
    return args


def take_console(env) -> str | None:
    """Puts the named pipe OURS_EMU_CONSOLE, if it is set, on standard input,
    which `-serial mon:stdio` reads: `./ours emu console` types into it. Opened
    for writing too, so there is no end of file when a client leaves."""
    path = env.get("OURS_EMU_CONSOLE")
    if path:
        pipe = os.open(path, os.O_RDWR)
        os.dup2(pipe, 0)
        os.close(pipe)
    return path


def main(argv: list[str]) -> int:
    out = Path(os.environ.get("OUT") or ROOT / "out/bringup.x86")
    image = Path(os.environ.get("IMAGE") or out / "kernel.dev.obi")
    work = Path(os.environ.get("WORK") or "/tmp/ours-boot")
    shim = Path(os.environ.get("SHIM") or out / SHIM)

    if not shim.is_file():
        die(f"missing shim: {shim}")
    if not image.is_file():
        die(f"missing image: {image}")

    tools = host_tools()
    tools.require()
    env = tools.environ()

    esp_img = build_esp(work, shim, image, env)

    shutil.copy2(tools.firmware_code, work / "code.fd")
    shutil.copy2(tools.firmware_vars, work / "vars.fd")

    # A count, not a flag: NUMA=1 still means the designed four-node machine,
    # and anything above it is that many generated nodes.
    numa = int(os.environ.get("NUMA") or 0)
    memless = int(os.environ.get("MEMLESS") or 0)
    for name, count in (("NUMA", numa), ("MEMLESS", memless)):
        if count < 0:
            die(f"{name}={count} is a node count and cannot be negative")
    designed = numa == 1
    nodes = len(NUMA_NODES) if designed else numa
    slit = os.environ.get("SLIT") == "1"
    if (memless or slit) and numa < 2:
        die("MEMLESS and SLIT shape a generated machine: they need NUMA=<n>, n >= 2")
    if numa and not 0 <= memless < nodes:
        die(f"MEMLESS={memless} must leave at least one of the {nodes} nodes with memory")
    memory_nodes = nodes - memless
    # Defaults that make the topology above come out whole: 8 CPUs to split
    # 2/2/3/1, and memory that divides by four.
    #
    # A generated machine splits as close to 1 GiB as its node count divides
    # into. Small on purpose: it exists for its node count, not its memory.
    # 16M a node is the floor, since a node has to hold more than the
    # bookkeeping for itself.
    generated_mem = max(16, 1024 // memory_nodes) * memory_nodes if nodes else 0
    default_mem = 512 if not numa else (1024 if designed else generated_mem)
    mem = int(os.environ.get("MEM") or default_mem)
    # Four CPUs by default, not one. The kernel brings up every CPU the MADT
    # reports and spreads threads over them, and almost none of that code is
    # exercised by a uniprocessor boot: the 16-bit trampoline, the per-CPU
    # areas, the reschedule IPIs, the remote run-queue inserts, the local
    # APIC's own software enable. Every one of those held a bug a single-CPU
    # boot could not see. Pass SMP=1 to compare against a uniprocessor run when
    # a failure might be an SMP race.
    smp = int(os.environ.get("SMP") or (8 if numa else 4))
    if memless and smp < nodes:
        die(f"MEMLESS deals the CPUs out over all {nodes} nodes, so SMP={smp} is too few")

    # CPU model matters: the kernel is built -march=x86-64-v2, and QEMU's
    # default qemu64 model is roughly v1 -- it does not advertise POPCNT, so the
    # first popcntq the compiler emits raises #UD. Nehalem is the canonical v2
    # baseline.
    qemu = tools.qemu
    disk = os.environ.get("DISK")
    nvme_disk = os.environ.get("NVME_DISK")
    # The QMP socket, served when QMP= names a path: the hot-plug demo's
    # host side adds devices through it while the machine runs. A stale
    # socket from an earlier run is removed first; QEMU refuses to serve on
    # one that exists.
    qmp = os.environ.get("QMP")
    qmp_args = []
    if qmp:
        qmp_path = Path(qmp)
        qmp_path.unlink(missing_ok=True)
        qmp_args = ["-qmp", f"unix:{qmp_path},server,nowait"]
    cmd = [
        str(qemu),
        "-M", "q35", "-cpu", os.environ.get("CPU", "Nehalem"),
        "-m", str(mem), "-smp", smp_arg(smp, int(os.environ.get("SOCKETS") or 1)),
        *(numa_args(mem, nodes, smp, designed, memless, slit) if numa else []),
        *([] if os.environ.get("REBOOT") == "1" else ["-no-reboot"]),
        *([] if os.environ.get("GUI") == "1" else ["-nographic"]),
        "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={work}/code.fd",
        "-drive", f"if=pflash,format=raw,unit=1,file={work}/vars.fd",
        "-drive", f"format=raw,file={esp_img}",
        *(disk_args(disk) if disk else []),
        *(nvme_args(nvme_disk) if nvme_disk else []),
        *qmp_args,
        "-serial", "mon:stdio",
        *argv,
    ]

    # execv rather than subprocess: this process has nothing left to do, and
    # callers (`./ours debug`, VS Code's task terminal) send signals to the pid
    # they started. Staying alive in between would swallow them.
    # Every emulator of the tree starts here, so this is where one is counted
    # and listed. A caller with a timeout takes the slot itself, before it
    # starts the clock. QEMU inherits both descriptors and holds them for as
    # long as it runs.
    for slot in emu_instances.acquire():
        os.set_inheritable(slot.fileno(), True)
    # Last, so that the programs run above did not read what was typed for the guest.
    console = take_console(env)
    try:
        emu_instances.register(env, image=str(image), smp=smp, mem=mem, console=console, qmp=qmp)
    except emu_instances.NameTaken as taken:
        die(f"an emulator called {taken} is already there; see ./ours emu list")

    sys.stdout.flush()
    os.execve(str(qemu), cmd, env)

