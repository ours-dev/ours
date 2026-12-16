#!/usr/bin/env python3
"""Guest instructions between two entries of a function, counted by single-stepping.

    SMP=2 python3 scripts/step_count.py --root ROOT --out out/pi --label rr \
        --function 'ours::task::Thread::Current::yield()' \
        --command 'switch.bench samples=100000' --intervals 100 --csv FILE.csv

Boots ROOT/OUT under QEMU with its gdb stub, runs the kernel-shell command
(long enough to still be running when the stepping is done), stops the machine,
sets a breakpoint on the function, and steps the CPU that hit it one
instruction at a time until the function is entered again. The steps between
two entries are one sample, written to FILE.csv in the format
scripts/perf_stats.py reads (case LABEL, metric `insns`).

A step is one guest instruction, and QEMU delivers no interrupt and runs no
timer to a CPU while it steps, so a count is the path's own: no tick, no
console, no work of another CPU. That is what makes it exact: the same path
gives the same count on every run, and two images that differ by six
instructions on it say so. It is not a time. What a processor does with the
instructions (caches, branch prediction) is not in it.

The symbol is looked up in ROOT/OUT's debug kernel with llvm-nm and added to
the kernel's load address; run from any directory.

SMP=1 does not boot on this kernel (the APIC timer calibration never ends), so
give SMP=2 or more. The CPU stepped is the one the breakpoint stops on: the
command must make the function run on one CPU only.
"""
from __future__ import annotations

import argparse
import re
import socket
import subprocess
import sys
import time
from pathlib import Path

# Where the kernel is loaded: the high half, the same for every image.
KERNEL_BASE = 0xFFFFFF8840000000
ELF = "kernel_x86.dbg.1/obj/kernel/products/bin/vmours.with-tests"
SETTLE_BENCH = 4  # seconds for the command to be past its start-up when it is stopped


def symbol_address(root: Path, out: str, name: str) -> int:
    nm = root / "prebuilt/clang/llvm-23/bin/llvm-nm"
    text = subprocess.run([str(nm), "-C", str(root / out / ELF)], capture_output=True,
                          text=True, check=True).stdout
    for line in text.splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[2] == name and parts[1] in "tT":
            return KERNEL_BASE + int(parts[0], 16)
    raise SystemExit(f"no function {name!r} in {out}")


class Remote:
    """The gdb remote protocol, as far as stepping needs it."""

    def __init__(self, port: int) -> None:
        for _ in range(100):
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=60)
                break
            except OSError:
                time.sleep(0.2)
        else:
            raise SystemExit("QEMU's gdb stub did not answer")
        self.buf = b""

    def ask(self, data: str) -> str:
        self.sock.sendall(f"${data}#{sum(data.encode()) & 0xFF:02x}".encode())
        while True:
            start = self.buf.find(b"$")
            end = self.buf.find(b"#", start + 1) if start >= 0 else -1
            if end >= 0 and len(self.buf) >= end + 3:
                packet = self.buf[start + 1:end].decode()
                self.buf = self.buf[end + 3:]
                self.sock.sendall(b"+")
                return packet
            chunk = self.sock.recv(65536)
            if not chunk:
                raise SystemExit("QEMU's gdb stub closed")
            self.buf += chunk

    def pc(self) -> int:
        # Register 16 is rip in gdb's numbering of x86-64.
        return int.from_bytes(bytes.fromhex(self.ask("p10")), "little")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", type=Path, required=True, help="the tree to boot")
    parser.add_argument("--out", required=True, help="its build directory, e.g. out/pi")
    parser.add_argument("--label", required=True, help="the case name of the samples")
    parser.add_argument("--function", required=True, help="demangled name, as llvm-nm -C prints it")
    parser.add_argument("--command", required=True, help="kernel-shell command that runs it")
    parser.add_argument("--intervals", type=int, default=100)
    parser.add_argument("--csv", type=Path, required=True)
    parser.add_argument("--port", type=int, default=0, help="gdb stub port (default: derived)")
    args = parser.parse_args(argv)

    root = args.root.resolve()
    sys.path.insert(0, str(root / "scripts"))
    import kshell_run  # the tree's own, which knows its own images
    from boot_logdir import log_directory

    port = args.port or 20000 + sum(args.label.encode()) % 2000
    real_popen = subprocess.Popen

    def popen(cmd, **kwargs):
        # kshell_run starts QEMU through scripts/qemu_boot.py, which passes what
        # follows its own arguments on to QEMU.
        if len(cmd) > 1 and str(cmd[1]).endswith("qemu_boot.py"):
            cmd = list(cmd) + ["-gdb", f"tcp:127.0.0.1:{port}"]
        return real_popen(cmd, **kwargs)

    subprocess.Popen = popen

    entry = symbol_address(root, args.out, args.function)
    build = root / args.out
    logdir = log_directory("ours-step-count", build)
    logdir.mkdir(parents=True, exist_ok=True)
    console = kshell_run.Console(build, "dbg", logdir, 0)
    try:
        end = re.compile(re.escape(kshell_run.END_MARKER))
        if not console.wait_for(end, time.monotonic() + 120):
            print("the boot did not end", file=sys.stderr)
            return 1
        console.drain(kshell_run.SETTLE)
        console.type(args.command)
        time.sleep(SETTLE_BENCH)

        # A debugger that connects has stopped the machine already.
        remote = Remote(port)
        remote.ask("?")
        if remote.ask(f"Z0,{entry:x},1") != "OK":
            print("the breakpoint was refused", file=sys.stderr)
            return 1
        stop = remote.ask("vCont;c")
        thread = re.search(r"thread:(?:p[0-9a-f]+\.)?([0-9a-f]+)", stop)
        if thread is None or remote.ask(f"Hg{thread.group(1)}") != "OK" or remote.pc() != entry:
            print(f"stopped somewhere else: {stop}", file=sys.stderr)
            return 1
        remote.ask(f"z0,{entry:x},1")

        counts = []
        for _ in range(args.intervals):
            steps = 0
            while True:
                remote.ask(f"vCont;s:{thread.group(1)}")
                steps += 1
                if remote.pc() == entry:
                    break
            counts.append(steps)
    finally:
        console.close()

    with args.csv.open("w") as sink:
        sink.write("case,metric,unit,value\n")
        for count in counts:
            sink.write(f"{args.label},insns,insns,{count}.000\n")
    print(f"{args.label}: {len(counts)} intervals, {min(counts)} to {max(counts)} instructions")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
