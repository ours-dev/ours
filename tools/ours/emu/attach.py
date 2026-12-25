"""`./ours emu console`: the serial line of an emulator that runs in the
background.

Such an emulator writes its serial line into its log and reads the named pipe
`emu start` made for it (qemu.take_console()). A client shows the log as it
grows and writes what is typed into the pipe, so it comes and goes while the
machine runs.
"""
from __future__ import annotations

import contextlib
import fcntl
import os
import select
import signal
import sys
import termios
import time

from ours.emu import instances as emu_instances

DETACH = b"\x1d"  # Ctrl-]
HISTORY = 30      # lines of the log shown on attaching
WINDOW = 1 << 16  # and the bytes at its end they are looked for in


def say(text: str) -> None:
    print(f"\nemu: {text}", file=sys.stderr, flush=True)


def show(data: bytes) -> None:
    if data:
        sys.stdout.buffer.write(data)
        sys.stdout.flush()


@contextlib.contextmanager
def keys_to_the_guest(fd: int):
    """While inside, a terminal on |fd| passes each key on as it is typed, with
    no line editing, echo or signals at this end, so Ctrl-C reaches the guest.
    Output processing stays: a bare newline in the log still returns the
    carriage."""
    if not os.isatty(fd):
        yield
        return
    before = termios.tcgetattr(fd)
    raw = termios.tcgetattr(fd)
    raw[0] &= ~(termios.BRKINT | termios.ICRNL | termios.INPCK | termios.ISTRIP | termios.IXON)
    raw[3] &= ~(termios.ECHO | termios.ICANON | termios.IEXTEN | termios.ISIG)
    raw[6][termios.VMIN] = 1
    raw[6][termios.VTIME] = 0
    # Killed, this process still gives the terminal back.
    for signum in (signal.SIGHUP, signal.SIGTERM):
        signal.signal(signum, lambda *_: sys.exit(1))
    termios.tcsetattr(fd, termios.TCSADRAIN, raw)
    try:
        yield
    finally:
        termios.tcsetattr(fd, termios.TCSADRAIN, before)


def running(instance: dict) -> bool:
    return any((i["name"], i["pid"]) == (instance["name"], instance["pid"])
               for i in emu_instances.instances())


def send(pipe: int, data: bytes) -> None:
    while data:
        select.select([], [pipe], [])
        data = data[os.write(pipe, data):]


def relay(instance: dict, log, pipe: int) -> int:
    name, keys = instance["name"], sys.stdin.fileno()
    with keys_to_the_guest(keys):
        say(f"attached to {name}: Ctrl-] detaches, Ctrl-A x ends the emulator, "
            "Ctrl-A c is its monitor")
        log.seek(max(0, os.fstat(log.fileno()).st_size - WINDOW))
        show(b"".join(log.read().splitlines(keepends=True)[-HISTORY:]))
        look_again = 0.0
        while True:
            show(log.read())
            if time.monotonic() >= look_again:
                if not running(instance):
                    show(log.read())
                    break
                look_again = time.monotonic() + 0.5
            if not select.select([keys], [], [], 0.05)[0]:
                continue
            typed = os.read(keys, 1024)
            before, detach, _ = typed.partition(DETACH)
            try:
                send(pipe, before)
            except BrokenPipeError:
                break
            if detach or not typed:
                say(f"detached; {name} is still running")
                return 0
        say(f"{name} ended")
        return 0


def attach(instance: dict) -> int:
    """Types at the emulator of the record |instance| until detached."""
    name, pipe = instance["name"], instance.get("console")
    if instance["state"] != "active":
        say(f"{name} is still waiting for a QEMU slot")
        return 1
    if not pipe:
        say(f"{name} has no console to attach to; `./ours emu start` without --console "
            "or --debug gives an emulator one")
        return 1
    with open(f"{pipe}.lock", "a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            say(f"someone is already attached to {name}")
            return 1
        try:
            writer = os.open(pipe, os.O_WRONLY | os.O_NONBLOCK)  # fails with no reader
        except OSError as error:
            say(f"cannot reach {name}: {error}")
            return 1
        try:
            with open(instance["log"], "rb") as log:
                return relay(instance, log, writer)
        finally:
            os.close(writer)
