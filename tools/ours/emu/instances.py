#!/usr/bin/env python3
"""The emulators of every worktree, running or queued: what `./ours emu` lists.

Each is one record (common/records.py) beside the slots of common/host_gate.py.
`./ours qemu` writes its own just before it execs QEMU, which inherits the lock,
so the record is live for exactly as long as QEMU is.
"""
from __future__ import annotations

from ours import ROOT
import os
import sys
import time
from collections.abc import Mapping
from pathlib import Path

from ours.common import host_gate, records
from ours.common.records import NameTaken, Record  # noqa: F401

# The name an instance starts with is the command that asked for it, which
# cli.py leaves in sys.argv[0] as "ours <words>"; these say it otherwise.
KINDS = {"test": "boot", "qemu": "emu"}


def directory() -> Path:
    return host_gate.directory() / "instances"


def publish(key: str, fields: dict) -> Record:
    return records.publish(directory(), key, fields)


def instances() -> list[dict]:
    return records.live(directory())


def own_command() -> str:
    """The command this process runs, or else the program it is."""
    return Path(sys.argv[0]).stem


def own_kind() -> str:
    words = own_command().removeprefix("ours ")
    return "emu" if words in ("", "-c") else KINDS.get(words, words.replace(" ", "-"))


def _fields(env: Mapping[str, str], state: str, **more) -> dict:
    name = env.get("OURS_EMU_NAME") or f"{env.get('OURS_EMU_KIND') or own_kind()}-{os.getpid()}"
    what = env.get("OURS_EMU_WHAT") or " ".join([own_command(), *sys.argv[1:]])
    # Who took the slot: a launcher that has ended leaves it to its QEMU.
    holder = int(env.get("OURS_EMU_HOLDER") or os.getpid())
    return dict(name=name, state=state, pid=os.getpid(), holder=holder, tree=str(ROOT), what=what,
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
        child["OURS_EMU_HOLDER"] = str(os.getpid())
        held = [pool for pool in child.get("OURS_GATE_HELD", "").split(",") if pool]
        child["OURS_GATE_HELD"] = ",".join([*held, "qemu"])
    return child


def register(env: Mapping[str, str], **machine) -> Record:
    """This process's record as a running emulator, for the exec to inherit."""
    fields = _fields(env, "active", **machine)
    record = publish(fields["name"], fields)
    os.set_inheritable(record.fileno(), True)
    return record
