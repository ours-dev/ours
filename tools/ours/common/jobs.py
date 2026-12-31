"""What each `./ours build`, `test`, `check` and `commit` is doing, for the
monitor's page to show.

A job is one command typed. Its file, beside the slots of host_gate.py, is only
ever appended to: a line for each stage planned, begun, ended or skipped. A
command that another one runs appends to that one's file, which OURS_JOB names.
The file is held as common/records.py describes, so a command that was killed
shows as cut short. The first stage makes the file: a command without stages
leaves none.

Design: .agents/tasks/monitor-tasks/DESIGN.md.
"""
from __future__ import annotations

import contextlib
import itertools
import json
import os
import time
from collections.abc import Iterator
from pathlib import Path

from ours import ROOT
from ours.common import host_gate, records

VARIABLE = "OURS_JOB"  # the file of the job this process is part of
KEPT = 20              # jobs that are over, when a new one begins

# The stages there are, and why one may be skipped. monitor/tasks.py has the
# words for each.
STAGES = ("lint", "build", "tidy", "tool-tests", "host-tests", "boot-dbg", "boot-rel", "ktest",
          "debugger", "ninja", "commit")
REASONS = ("passed-before", "nothing-to-check", "no-dbg-boot")

_ids = itertools.count(1)


def directory() -> Path:
    return host_gate.directory() / "jobs"


class Command:
    """A command being run. One whose |status| nobody sets was cut short."""

    def __init__(self, text: str):
        self.text = text
        self.status: int | None = None
        self.record: records.Record | None = None


_command: Command | None = None


@contextlib.contextmanager
def command(text: str) -> Iterator[Command]:
    """Makes the stages of the body one job, unless they are part of another
    command's."""
    global _command
    here = Command(text)
    if os.environ.get(VARIABLE) or _command is not None or not host_gate.enabled():
        yield here
        return
    _command = here
    try:
        yield here
    except SystemExit as leaving:
        here.status = leaving.code if isinstance(leaving.code, int) else int(bool(leaving.code))
        raise
    finally:
        _command = None
        if here.record is not None:
            if here.status is not None:
                _tell(exit=here.status)
            os.environ.pop(VARIABLE, None)
            here.record.leave()


def _begin_record() -> None:
    """Makes the file of the command this process was started for."""
    assert _command is not None
    now = time.time()
    over = [path for path in sorted(directory().glob("*.jsonl")) if not records.held(path)]
    for path in over[:-KEPT]:
        records.reap(path)
    _command.record = records.publish(
        directory(), f"{now:.6f}-{os.getpid()}",
        {"at": now, "pid": os.getpid(), "command": _command.text, "tree": str(ROOT)}, ".jsonl")
    os.environ[VARIABLE] = str(_command.record.path)


def _tell(**event) -> None:
    # What is told is for a reader elsewhere: a full disk, or a directory that
    # cannot be written, is no reason for a build to fail.
    with contextlib.suppress(OSError):
        if not os.environ.get(VARIABLE):
            if _command is None:
                return
            _begin_record()
        line = json.dumps({"at": time.time(), "pid": os.getpid(), **event}) + "\n"
        fd = os.open(os.environ[VARIABLE], os.O_WRONLY | os.O_APPEND)
        try:
            os.write(fd, line.encode())
        finally:
            os.close(fd)


def _known(names: tuple[str, ...]) -> list[str]:
    if unknown := set(names).difference(STAGES):
        raise ValueError(f"no such stage: {', '.join(sorted(unknown))}")
    return list(names)


def plan(*names: str) -> None:
    """Says which stages are to come, in order. Those a command around this
    one has planned already are not added again."""
    _tell(plan=_known(names))


def round_of(index: int, of: int, *names: str) -> None:
    """Run |index| of |of| over the stages |names|, which start over."""
    _tell(round=index, of=of, plan=_known(names))


def skip(name: str, why: str) -> None:
    if why not in REASONS:
        raise ValueError(f"no such reason: {why}")
    _tell(skip=_known((name,))[0], why=why)


class Stage:
    """A stage that has begun. |note| is a name to tell it apart by. For
    stage(), |ok| and the counts are what the body leaves in them."""

    def __init__(self, name: str, note: str):
        self.ok = True
        self.passed: int | None = None
        self.failed: int | None = None
        self._id = f"{os.getpid()}-{next(_ids)}"
        _tell(begin=_known((name,))[0], id=self._id, note=note)

    def end(self, ok: bool, at: float | None = None) -> None:
        """|at| is when it ended, if that was before this call."""
        _tell(end=self._id, ok=ok, passed=self.passed, failed=self.failed,
              **({} if at is None else {"at": at}))


def begin(name: str, note: str = "") -> Stage:
    return Stage(name, note)


@contextlib.contextmanager
def stage(name: str, note: str = "", sealed: bool = False) -> Iterator[Stage]:
    """The body is stage |name|. It failed if it raises or clears |ok|, and
    Ctrl-C leaves it cut short. What a |sealed| one runs is not part of the job,
    whatever stages it has."""
    one = begin(name, note)
    file = os.environ.pop(VARIABLE, None) if sealed else None
    over = True
    try:
        yield one
    except KeyboardInterrupt:
        over = False
        raise
    except BaseException:
        one.ok = False
        raise
    finally:
        if file is not None:
            os.environ[VARIABLE] = file
        if over:
            one.end(one.ok)


def _pending(name: str) -> dict:
    return {"name": name, "state": "pending", "note": "", "why": None, "passed": None,
            "failed": None, "began": None, "ended": None}


def _fold(events: list[dict], live: bool) -> dict:
    """What |events| of one job add up to."""
    first = events[0]
    job = {"command": first["command"], "tree": first["tree"], "started": first["at"],
           "ended": None, "last": max(event["at"] for event in events), "round": None,
           "pids": list(dict.fromkeys(event["pid"] for event in events))}
    stages: list[dict] = []

    def pending(name: str) -> dict | None:
        return next((s for s in stages if s["name"] == name and s["state"] == "pending"), None)

    def put(name: str) -> dict:
        """The stage |name| still to come, or a new one before those."""
        if (found := pending(name)) is None:
            found = _pending(name)
            ahead = (i for i, s in enumerate(stages) if s["state"] == "pending")
            stages.insert(next(ahead, len(stages)), found)
        return found

    def add(names: list[str]) -> None:
        there = [s["name"] for s in stages if s["state"] == "pending"]
        for name in names:
            if name in there:
                there.remove(name)
            else:
                stages.append(_pending(name))

    for event in events[1:]:
        if "round" in event:
            job["round"] = [event["round"], event["of"]]
            stages[:] = [s for s in stages if s["name"] not in event["plan"]]
        if "plan" in event:
            add(event["plan"])
        elif "begin" in event:
            put(event["begin"]).update(state="running", began=event["at"], id=event["id"],
                                       note=event["note"])
        elif "end" in event:
            for one in stages:
                if one.get("id") == event["end"]:
                    one.update(state="passed" if event["ok"] else "failed", ended=event["at"],
                               passed=event["passed"], failed=event["failed"])
        elif "skip" in event:
            put(event["skip"]).update(state="skipped", why=event["why"])
        elif "exit" in event:
            job.update(ended=event["at"], state="failed" if event["exit"] else "passed")
    if "state" not in job:
        job["state"] = "running" if live else "interrupted"
    if job["state"] != "running":
        for one in stages:
            one["state"] = {"pending": "unreached", "running": "interrupted"}.get(
                one["state"], one["state"])
    for one in stages:
        one.pop("id", None)
    return {**job, "stages": stages}


def every() -> list[dict]:
    """The jobs that run and the last that are over, oldest first."""
    found = []
    for path in sorted(directory().glob("*.jsonl")):
        # Looked at before it is read: one that ends in between is read whole.
        live = records.held(path)
        with contextlib.suppress(OSError, ValueError):
            events = [json.loads(line) for line in path.read_text().splitlines()]
            found.append({"key": path.stem, **_fold(events, live)})
    return found
