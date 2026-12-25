# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""The ticket record. Pure: nothing here reads a file or runs git.

Design: .agents/tasks/ticket-system/DESIGN.md.
"""
from __future__ import annotations

import re
from dataclasses import dataclass
from datetime import date, datetime

SEVERITIES = ("High", "Medium", "Low")
STATES = ("open", "claimed", "blocked", "done", "wontfix")

# The header lines of a ticket file, in the order they are written.
FIELDS = ("id", "title", "module", "severity", "state", "opened", "due", "owner",
          "worktree", "branch", "claimed", "closed", "commit", "source")
ABSENT = "-"
_LOG_LINE = re.compile(r"- (\S+) (\S+) ([a-z-]+)(?:: (.*))?")


class RecordError(ValueError):
    """A ticket file that cannot be read."""


@dataclass(frozen=True)
class Entry:
    """One line of a ticket's log."""
    at: datetime
    agent: str
    action: str
    note: str = ""


@dataclass(frozen=True)
class Ticket:
    number: int
    title: str
    module: str
    severity: str
    state: str
    opened: datetime
    due: date
    owner: str | None = None
    worktree: str | None = None
    branch: str | None = None
    claimed: datetime | None = None
    closed: datetime | None = None
    commit: str | None = None
    source: str | None = None
    detail: str = "None"
    log: tuple[Entry, ...] = ()

    @property
    def name(self) -> str:
        return ticket_name(self.number)


def ticket_name(number: int) -> str:
    return f"T-{number:04d}"


def _text(value) -> str:
    if value is None:
        return ABSENT
    if isinstance(value, datetime):
        return value.isoformat(timespec="seconds")
    return str(value)


def render(ticket: Ticket) -> str:
    """The ticket's file."""
    values = {"id": ticket.name, **{key: getattr(ticket, key) for key in FIELDS[1:]}}
    lines = [f"{key}: {_text(values[key])}" for key in FIELDS]
    lines += ["", "## Detail", "", ticket.detail, "", "## Log", ""]
    for entry in ticket.log:
        note = f": {entry.note}" if entry.note else ""
        lines.append(f"- {_text(entry.at)} {entry.agent} {entry.action}{note}")
    return "\n".join(lines) + "\n"


def parse(text: str, where: str) -> Ticket:
    """The ticket in |text|, the file |where|."""
    header, found, rest = text.partition("\n\n## Detail\n\n")
    # The last one: the detail is free text and may hold such a heading.
    detail, log_found, log = rest.rpartition("\n\n## Log\n\n")
    if not found or not log_found:
        raise RecordError(f"{where}: no '## Detail' and '## Log' sections")

    values = {}
    for line in header.split("\n"):
        key, colon, value = line.partition(": ")
        if not colon or key not in FIELDS or key in values:
            raise RecordError(f"{where}: not a header line: {line!r}")
        values[key] = None if value == ABSENT else value
    missing = [key for key in FIELDS if key not in values]
    if missing:
        raise RecordError(f"{where}: no {', '.join(missing)}")

    try:
        number = int(re.fullmatch(r"T-(\d{4,})", values.pop("id") or "").group(1))
        for key in ("opened", "claimed", "closed"):
            if values[key] is not None:
                values[key] = datetime.fromisoformat(values[key])
        values["due"] = date.fromisoformat(values["due"])
    except (AttributeError, TypeError, ValueError) as error:
        raise RecordError(f"{where}: bad id or date: {error}") from error
    for key, allowed in (("severity", SEVERITIES), ("state", STATES)):
        if values[key] not in allowed:
            raise RecordError(f"{where}: {key} {values[key]} is not one of {', '.join(allowed)}")

    entries = []
    for line in log.split("\n"):
        if not line:
            continue
        match = _LOG_LINE.fullmatch(line)
        if not match:
            raise RecordError(f"{where}: not a log line: {line!r}")
        at, agent, action, note = match.groups()
        try:
            entries.append(Entry(datetime.fromisoformat(at), agent, action, note or ""))
        except ValueError as error:
            raise RecordError(f"{where}: bad time in the log: {error}") from error
    return Ticket(number=number, detail=detail, log=tuple(entries), **values)
