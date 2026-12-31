#!/usr/bin/env python3
"""Keeps the builds and QEMU boots of every worktree from taking the whole
machine.

A slot is a lock file in one directory the whole machine shares, held with
flock(): it is free again when the last descriptor on it closes, so a killed
holder leaves nothing to clean up, and a child that inherited the descriptor
keeps it for as long as it runs. No process holds slots of two pools while it
waits for one, so waiting cannot deadlock.

Off with OURS_GATE=0, and on CI. OURS_QEMU_SLOTS and OURS_BUILD_JOBS change
the limits.
"""
from __future__ import annotations

import contextlib
import fcntl
import os
import re
import sys
import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import NamedTuple

from ours.common import records

POLL = 0.2     # seconds between looks for a free slot
NOTICE = 60.0  # seconds between lines saying what is being waited for


def enabled() -> bool:
    return os.environ.get("OURS_GATE") != "0" and not os.environ.get("CI")


def held(pool: str) -> bool:
    """An ancestor holds |pool| on this process's behalf."""
    return pool in os.environ.get("OURS_GATE_HELD", "").split(",")


def capacity(pool: str) -> int:
    if pool == "build":
        return 1
    # Never under two: `./ours test` boots its two images side by side.
    return max(2, int(os.environ.get("OURS_QEMU_SLOTS") or (os.cpu_count() or 4) // 4 + 1))


def build_jobs() -> int:
    return int(os.environ.get("OURS_BUILD_JOBS") or max(2, (os.cpu_count() or 4) // 2 + 1))


def directory() -> Path:
    return Path(os.environ.get("OURS_GATE_DIR") or Path.home() / "Library/Caches/ours-gate")


class Slot:
    def __init__(self, fd: int):
        self._fd = fd

    def fileno(self) -> int:
        return self._fd

    def close(self) -> None:
        # Closing, never unlocking: unlocking would take the slot from a child
        # that still runs with the same descriptor.
        if self._fd >= 0:
            os.close(self._fd)
            self._fd = -1


def _try_lock(path: Path) -> int | None:
    fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o666)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        os.close(fd)
        return None
    return fd


class Holder(NamedTuple):
    pid: int
    directory: str

    def __str__(self) -> str:
        return f"pid {self.pid} in {self.directory}"


def holders(pool: str) -> list[Holder | None]:
    """Who holds each slot of |pool|, None for a free one. A look holds a free
    slot for that moment; a command that wanted it then gets it POLL later."""
    found: list[Holder | None] = []
    for index in range(capacity(pool)):
        path = directory() / f"{pool}-{index}.lock"
        said = records.held(path) and re.match(r"pid (\d+) in (.+)", path.read_text(errors="replace"))
        found.append(Holder(int(said[1]), said[2]) if said else None)
    return found


def waiting_builds() -> list[dict]:
    """The commands that wait for the build slot, in no order of their turns:
    whoever looks first when it is free gets it."""
    return records.live(directory() / "waiting")


def acquire(pool: str, count: int = 1,
            on_wait: Callable[[], object] | None = None) -> list[Slot]:
    """Waits for |count| slots of |pool|, at most its capacity, and returns
    them: none when the gate is off or the pool is already held. |on_wait| is
    called once if there is a wait, and what it returns is closed after it."""
    if not enabled() or held(pool):
        return []
    size = capacity(pool)
    count = min(count, size)
    root = directory()
    root.mkdir(parents=True, exist_ok=True)

    started = time.monotonic()
    said = None
    note = None

    def waiting(others: list[str]) -> None:
        nonlocal said, note
        if said is None and on_wait is not None:
            note = on_wait()
        now = time.monotonic()
        if said is None or now - said >= NOTICE:
            said = now
            names = "; ".join(others) or "others queued ahead"
            print(f"gate: waiting for a {pool} slot ({now - started:.0f}s): {names}",
                  file=sys.stderr, flush=True)

    # One waiter at a time gathers slots and keeps what it has, so a request
    # for two is not starved by a stream of requests for one.
    turnstile = os.open(root / f"{pool}.queue", os.O_RDWR | os.O_CREAT, 0o666)
    slots: dict[int, Slot] = {}
    try:
        while True:
            try:
                fcntl.flock(turnstile, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                waiting([])
                time.sleep(POLL)
        while True:
            others = []
            for index in range(size):
                if len(slots) == count or index in slots:
                    continue
                path = root / f"{pool}-{index}.lock"
                fd = _try_lock(path)
                if fd is None:
                    others.append(path.read_text(errors="replace").strip())
                    continue
                os.ftruncate(fd, 0)
                os.write(fd, str(Holder(os.getpid(), os.getcwd())).encode())
                slots[index] = Slot(fd)
            if len(slots) == count:
                return list(slots.values())
            waiting(others)
            time.sleep(POLL)
    except BaseException:
        for slot in slots.values():
            slot.close()
        raise
    finally:
        os.close(turnstile)
        if note is not None:
            note.close()


@contextlib.contextmanager
def ninja(binary: object, out: object, *targets: str) -> Iterator[list[str]]:
    """The command that runs |binary| on |out| under the build slot."""
    with build() as jobs:
        yield [str(binary), "-C", str(out), *jobs, *targets]


@contextlib.contextmanager
def build() -> Iterator[list[str]]:
    """Holds the build slot, for itself and every child, and yields the
    arguments that cap ninja's jobs."""
    def waiting() -> records.Record:
        return records.publish(directory() / "waiting", f"build-{os.getpid()}",
                               {"pid": os.getpid(), "tree": os.getcwd(), "started": time.time()})

    slots = acquire("build", on_wait=waiting)
    before = os.environ.get("OURS_GATE_HELD")
    if slots:
        os.environ["OURS_GATE_HELD"] = ",".join(filter(None, [before, "build"]))
    try:
        yield ["-j", str(build_jobs())] if enabled() else []
    finally:
        if slots:
            if before is None:
                os.environ.pop("OURS_GATE_HELD", None)
            else:
                os.environ["OURS_GATE_HELD"] = before
        for slot in slots:
            slot.close()
