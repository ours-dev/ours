"""One run of a kernel under the debugger, start to end: boot it held at its
reset vector, attach lldb with the kernel commands (emu/lldb_ours.py), run from
stop to stop, run commands at each, and shut the machine down. emu/lldb_probe.py
is the half that runs inside lldb.

A stop may have a line to type into the kernel shell. The probe sets the stop's
breakpoints first and then asks for the line, in a file; this side, which owns
the console, types it and says in another file when it has finished.

`./ours debug --break/--run/--type` and the debugger check of `./ours test` are
its callers, so what an agent types is what is tested.
"""
from __future__ import annotations

import json
import os
import re
import socket
import subprocess
import time
from pathlib import Path

from ours.test.console import Console
from ours.test.serial_log import END_MARKER, KTEST_END, PROMPT, RECENT_END
from ours.test.verdict import is_ktest, ktest_lists

LLDB = "/usr/bin/lldb"  # the prebuilt LLVM tree ships none
HERE = Path(__file__).resolve().parent
TAIL = 512  # characters searched again, for a match that straddles two reads

# Where physboot loads the kernel: KERNEL_ASPACE_BASE + ARCH_PHYSMAP_SIZE +
# 1 GiB. It moves if KASLR is ever switched on, and the boot log's "Reserve area
# k:head" line is the authority then.
SLIDE = "0xffffff8840000000"


def free_port() -> int:
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        return server.getsockname()[1]


def session(root: Path, out: Path, image: Path, elf: Path, logdir: Path, *,
            stops: list[dict], timeout: float) -> dict | str:
    """What the probe saw at each of |stops|, and under "guest" what a typed
    line printed; under "error", why it could not finish. A string if it could
    not start. The serial log is logdir/debug.log."""
    logdir.mkdir(parents=True, exist_ok=True)
    port = free_port()
    request, result, booted, ask, done = (logdir / name for name in (
        "debug.request.json", "debug.result.json", "debug.booted", "debug.type", "debug.done"))
    for stale in (result, booted, ask, done):
        stale.unlink(missing_ok=True)
    request.write_text(json.dumps(dict(
        elf=str(elf), slide=SLIDE, port=port, script=str(HERE / "lldb_ours.py"),
        result=str(result), booted=str(booted), ask=str(ask), done=str(done),
        stops=stops, timeout=timeout)))

    console = Console(out, "debug", logdir, silence=0, image=image,
                      qemu_args=("-S", "-gdb", f"tcp:127.0.0.1:{port}"))
    limit = timeout * len(stops) + 60
    try:
        if not wait_for_stub(port, console.proc, timeout):
            return f"QEMU opened no gdbstub, see {console.log_path}"
        said = logdir / "debug.lldb.log"
        with open(said, "w", encoding="utf-8") as log:
            lldb = subprocess.Popen(
                [LLDB, "--batch", "--no-lldbinit", "-o",
                 f"command script import {HERE / 'lldb_probe.py'}"],
                cwd=root, env=dict(os.environ, OURS_PROBE_REQUEST=str(request)),
                stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
            try:
                guest = serve(console, lldb, booted, ask, done, timeout=limit)
            finally:
                if lldb.poll() is None:
                    lldb.kill()
                    lldb.wait()
        if guest is None:
            return f"lldb did not finish within {limit:.0f}s, see {console.log_path}"
        if not result.is_file():
            return f"lldb wrote no report: {said.read_text(errors='replace').strip()[-500:]}"
        report = json.loads(result.read_text())
        if "error" in report:
            report["error"] = f"{report['error']} (serial log {console.log_path})"
        return dict(report, guest=guest)
    finally:
        console.close()


def finished_by(command: str) -> re.Pattern[str]:
    """What the guest prints once |command| is over: a kernel test's summary,
    another command's next prompt, or the end of a panic's report."""
    over = KTEST_END.pattern if is_ktest(command) and not ktest_lists(command) else re.escape(PROMPT)
    return re.compile(f"{over}|{re.escape(RECENT_END)}")


def serve(console, lldb, booted: Path, ask: Path, done: Path, timeout: float) -> str | None:
    """Reads the console while lldb runs the kernel: marks |booted| at the end
    of the boot, types the line |ask| names once it appears, and marks |done|
    when that line has finished. Returns what the guest printed after the line,
    or None if lldb is still running after |timeout| seconds."""
    deadline = time.monotonic() + timeout
    finished, tail, guest = None, "", []
    while lldb.poll() is None:
        if time.monotonic() > deadline:
            return None
        text = console.take(0.2)
        if console.gone:
            time.sleep(0.2)  # take() no longer waits
        window = tail + text
        tail = window[-TAIL:]
        if finished is None:
            if END_MARKER in window:
                booted.touch()
            if ask.is_file():
                line = ask.read_text()
                console.take(0.2)  # what was printed before the kernel stopped
                console.type(line)
                finished, tail = finished_by(line), ""
        else:
            guest.append(text)
            if finished.search(window):
                done.touch()
    if finished is not None:
        guest.append(console.take(0.2))
    return "".join(guest)


def wait_for_stub(port: int, qemu: subprocess.Popen, timeout: float) -> bool:
    """True once the stub's port is taken, which shows by refusing to be bound:
    connecting to look would be the debugger's one connection."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and qemu.poll() is None:
        with socket.socket() as probe:
            try:
                probe.bind(("127.0.0.1", port))
            except OSError:
                return True
        time.sleep(0.1)
    return False
