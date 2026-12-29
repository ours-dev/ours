#!/usr/bin/env python3
"""Watch a running emulator's kernel counters in a browser.

    ./ours monitor [NAME] [--port N] [--interval SECONDS]

NAME is an emulator of `./ours emu list`, started by `./ours emu start`; without
a name, the only one of this tree. The guest runs no code for this: its memory
is read through QMP. The page draws what each CPU's counters do in a second of
the host's time, and how busy each CPU was: it looks many times a second whether
the CPU is halted, so that share is an estimate. Ctrl-C ends it; the emulator
keeps running.
"""
from __future__ import annotations

import argparse
import contextlib
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Callable

from ours import ROOT
from ours.emu import manage
from ours.emu.qmp import Qmp
from ours.monitor import model, serve

NM = ROOT / "prebuilt/clang/llvm-23/bin/llvm-nm"

# Seconds between two looks at which CPUs are halted. The busy share is the
# share of looks, so fewer looks a second make it coarser.
POLL = 0.02


@contextlib.contextmanager
def guest_memory(socket_path: str):
    """Yields read(address, size) of the guest's virtual memory, as its first
    CPU maps it. The socket is free again afterwards, for `emu add-disk`."""
    try:
        qmp = Qmp(socket_path, timeout=5)
    except OSError as error:
        raise OSError(f"no answer on {socket_path}; has the emulator ended? ({error})") from None
    try:
        with tempfile.TemporaryDirectory() as directory:
            saved = Path(directory) / "memory"

            def read(address: int, size: int) -> bytes:
                address &= model.MASK
                # memsave takes the address as a signed 64-bit integer.
                signed = address - (1 << 64) if address >> 63 else address
                qmp.command("memsave", val=signed, size=size, filename=str(saved))
                return saved.read_bytes()

            yield read
    finally:
        qmp.close()


def layout_of(image: Path) -> model.Layout:
    elf = model.kernel_elf(image)
    listed = subprocess.run([str(NM), "-C", "--print-size", str(elf)], capture_output=True,
                            text=True)
    if listed.returncode:
        raise model.Mismatch(listed.stderr.strip() or f"llvm-nm failed on {elf}")
    return model.parse_symbols(listed.stdout)


def sample_every(monitor: serve.Monitor, seconds: float,
                 clock: Callable[[], float] = time.monotonic,
                 sleep: Callable[[float], None] = time.sleep) -> None:
    due = clock()
    while True:
        began = clock()
        # Half a look early, so that rounding does not put a sample off by one.
        if began >= due - POLL / 2:
            monitor.sample()
            due = began + seconds
        else:
            monitor.poll()
        sleep(max(0.0, POLL - (clock() - began)))


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(prog="ours monitor", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("name", nargs="?")
    parser.add_argument("--port", type=int, default=0, help="default: any free one")
    parser.add_argument("--interval", type=float, default=1.0,
                        help="seconds between samples (default: 1)")
    args = parser.parse_args(argv)
    if args.interval < 0.1:
        parser.error("--interval is at least 0.1")

    instance = manage.one_of(args.name)
    if instance is None:
        print("monitor: `./ours emu start` boots one", file=sys.stderr)
        return 1
    if not instance.get("qmp"):
        print(f"monitor: {instance['name']} serves no QMP socket; start it with "
              "`./ours emu start`", file=sys.stderr)
        return 1
    try:
        layout = layout_of(Path(instance["image"]))
    except (OSError, model.Mismatch) as error:
        print(f"monitor: {error}", file=sys.stderr)
        return 1

    monitor = serve.Monitor(layout, instance["smp"], lambda: guest_memory(instance["qmp"]),
                            interval=args.interval)
    try:
        server = serve.server(monitor, args.port)
    except OSError as error:
        print(f"monitor: port {args.port}: {error.strerror}", file=sys.stderr)
        return 1
    threading.Thread(target=sample_every, args=(monitor, args.interval), daemon=True).start()
    print(f"monitor: {instance['name']} at http://127.0.0.1:{server.server_address[1]}/ "
          "(Ctrl-C ends)", flush=True)
    with server, contextlib.suppress(KeyboardInterrupt):
        server.serve_forever()
    return 0
