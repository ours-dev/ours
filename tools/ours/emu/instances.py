#!/usr/bin/env python3
"""The emulators of every worktree, running or queued: what `./ours emu` lists.

Each is one file beside the slots of tools/ours/common/host_gate.py, locked by the
process it describes. `./ours qemu` writes its own just before it execs QEMU,
which inherits the lock, so the file is live for exactly as long as QEMU is.
A file nobody has locked is a dead emulator's, and whoever reads it removes it.
"""
from __future__ import annotations

from ours import ROOT
import contextlib
import fcntl
import json
import os
import sys
import time
from collections.abc import Mapping
from pathlib import Path

from ours.common import host_gate

# The name an instance starts with is the command that asked for it, which
# cli.py leaves in sys.argv[0] as "ours <words>"; these say it otherwise.
KINDS = {"test": "boot", "qemu": "emu"}


class NameTaken(Exception):
    pass


def directory() -> Path:
    return host_gate.directory() / "instances"


class Record:
    def __init__(self, path: Path, fd: int):
        self.path = path
        self._fd = fd

    def fileno(self) -> int:
        return self._fd

    def close(self) -> None:
        self.path.unlink(missing_ok=True)
        os.close(self._fd)


def _reap(path: Path) -> bool:
    """Removes |path| if nobody holds it. True when there is no record left."""
    try:
        fd = os.open(path, os.O_RDWR)
    except FileNotFoundError:
        return True
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        return False
    else:
        # Not a newer record that took the name since the open.
        with contextlib.suppress(FileNotFoundError):
            if os.stat(path).st_ino == os.fstat(fd).st_ino:
                os.unlink(path)
        return True
    finally:
        os.close(fd)


def publish(key: str, fields: dict) -> Record:
    """A record under |key|, held by this process. Written and locked before
    it gets its name, so no reader sees half of one or takes it for dead."""
    root = directory()
    root.mkdir(parents=True, exist_ok=True)
    draft = root / f".{key}.{os.getpid()}.draft"
    fd = os.open(draft, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o666)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        os.write(fd, json.dumps(fields).encode())
        final = root / f"{key}.json"
        _reap(final)
        try:
            os.link(draft, final)  # fails on a name in use, unlike rename
        except FileExistsError:
            raise NameTaken(key) from None
    except BaseException:
        os.close(fd)
        raise
    finally:
        draft.unlink(missing_ok=True)
    return Record(final, fd)


def instances() -> list[dict]:
    found = []
    for path in sorted(directory().glob("*.json")):
        if _reap(path):
            continue
        with contextlib.suppress(FileNotFoundError):
            found.append(json.loads(path.read_text()))
    return found


def own_command() -> str:
    """The command this process runs, or else the program it is."""
    return Path(sys.argv[0]).stem


def own_kind() -> str:
    words = own_command().removeprefix("ours ")
    return "emu" if words in ("", "-c") else KINDS.get(words, words.replace(" ", "-"))


def _fields(env: Mapping[str, str], state: str, **more) -> dict:
    name = env.get("OURS_EMU_NAME") or f"{env.get('OURS_EMU_KIND') or own_kind()}-{os.getpid()}"
    what = env.get("OURS_EMU_WHAT") or " ".join([own_command(), *sys.argv[1:]])
    return dict(name=name, state=state, pid=os.getpid(), tree=str(ROOT), what=what,
                log=env.get("OURS_EMU_LOG"), started=time.time(), **more)


def acquire(count: int = 1) -> list[host_gate.Slot]:
    """|count| QEMU slots, listed as waiting while there is a wait for them."""
    def waiting() -> Record:
        return publish(f"waiting-{os.getpid()}", _fields(os.environ, "waiting"))

    return host_gate.acquire("qemu", count, on_wait=waiting)


def child_env(env: Mapping[str, str], slots: list, log: object = None) -> dict:
    """|env| for a child that runs under |slots|: it takes none of its own,
    and its emulator is listed as this script's. Pass the slots' descriptors
    to the child with them."""
    child = dict(env, OURS_EMU_KIND=own_kind(),
                 OURS_EMU_WHAT=" ".join([own_command(), *sys.argv[1:]]))
    if log is not None:
        child["OURS_EMU_LOG"] = str(log)
    if slots:
        held = [pool for pool in child.get("OURS_GATE_HELD", "").split(",") if pool]
        child["OURS_GATE_HELD"] = ",".join([*held, "qemu"])
    return child


def register(env: Mapping[str, str], **machine) -> Record:
    """This process's record as a running emulator, for the exec to inherit."""
    fields = _fields(env, "active", **machine)
    record = publish(fields["name"], fields)
    os.set_inheritable(record.fileno(), True)
    return record
