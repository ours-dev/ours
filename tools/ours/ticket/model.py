# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""The ticket record and what may be done to it. Pure: nothing here reads a
file or runs git, and the current time is an argument.

Design: docs/design/261225/ticket-system.md.
"""
from __future__ import annotations

import re
from dataclasses import dataclass, replace
from datetime import date, datetime, timedelta

SEVERITIES = ("High", "Medium", "Low")
STATES = ("open", "claimed", "blocked", "done", "wontfix")
CLOSED = ("done", "wontfix")
DEADLINE_DAYS = {"High": 3, "Medium": 14, "Low": 60}
# A claim its owner has not touched for this long may be taken by another.
IDLE_LIMIT = timedelta(hours=48)
_OWNER = re.compile(r"agents/[A-Za-z0-9._-]+/[A-Za-z0-9._-]+")

# The header lines of a ticket file, in the order they are written.
FIELDS = ("id", "title", "module", "severity", "state", "opened", "due", "owner",
          "worktree", "branch", "claimed", "closed", "commit", "source")
OPTIONAL_FIELDS = ("github",)
ABSENT = "-"
_LOG_LINE = re.compile(r"- (\S+) (\S+) ([a-z-]+)(?:: (.*))?")


class RecordError(ValueError):
    """A ticket file that cannot be read."""


class Refused(Exception):
    """A command the ticket's state does not allow this agent."""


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
    github: int | None = None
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
    if ticket.github is not None:
        lines.append(f"github: #{ticket.github}")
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

    allowed_fields = set(FIELDS) | set(OPTIONAL_FIELDS)
    values = {}
    for line in header.split("\n"):
        key, colon, value = line.partition(": ")
        if not colon or key not in allowed_fields or key in values:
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
        raw_github = values.get("github")
        if raw_github is not None:
            gh_match = re.fullmatch(r"#?([1-9]\d*)", raw_github)
            if not gh_match:
                raise ValueError(f"bad github issue number: {raw_github!r}")
            values["github"] = int(gh_match.group(1))
        else:
            values["github"] = None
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


def _one_line(text: str) -> str:
    return " ".join(text.split())


def _reason(text: str) -> str:
    if not _one_line(text):
        raise Refused("say why: the reason is empty")
    return text


def _logged(ticket: Ticket, agent: str, now: datetime, action: str, note: str = "",
            **changes) -> Ticket:
    """|ticket| with |changes| and one more line of log."""
    if not _OWNER.fullmatch(agent):
        raise Refused(f"an agent is named agents/<tool>/<session>, not {agent!r}")
    entry = Entry(now, agent, action, _one_line(note))
    return replace(ticket, log=ticket.log + (entry,), **changes)


def _require(ticket: Ticket, *states: str) -> None:
    if ticket.state not in states:
        hint = {"blocked": "; `unblock` it with the answer first",
                "done": "; `reopen` it", "wontfix": "; `reopen` it"}.get(ticket.state, "")
        if ticket.state == "open" and "claimed" in states:
            hint = "; `claim` it first"
        raise Refused(f"{ticket.name} is {ticket.state}{hint}")


def _held(ticket: Ticket) -> Refused:
    heard = _text(_last_heard(ticket))
    return Refused(f"{ticket.name} is held by {ticket.owner}, last heard from {heard}")


def _require_owner(ticket: Ticket, agent: str) -> None:
    _require(ticket, "claimed")
    if ticket.owner != agent:
        raise _held(ticket)


def _last_heard(ticket: Ticket) -> datetime:
    """When the owner of a claimed ticket last logged something."""
    return max([ticket.claimed] + [entry.at for entry in ticket.log
                                   if entry.agent == ticket.owner and entry.at >= ticket.claimed])


def overdue(ticket: Ticket, now: datetime) -> bool:
    """Past the deadline's day and still not closed."""
    return ticket.state not in CLOSED and now.date() > ticket.due


def lapse(ticket: Ticket, now: datetime) -> str | None:
    """Why another agent may take this claim, or None while it stands."""
    if ticket.state != "claimed":
        return None
    if now - _last_heard(ticket) >= IDLE_LIMIT:
        return "no progress for 48 hours"
    # Once: a claim made after the deadline is not ended by it, or an overdue
    # ticket could be taken back the moment it was taken.
    if ticket.claimed.astimezone(now.tzinfo).date() <= ticket.due < now.date():
        return "the deadline passed under this claim"
    return None


def reopened_at(ticket: Ticket) -> datetime | None:
    return next((entry.at for entry in reversed(ticket.log) if entry.action == "reopened"), None)


def open_ticket(number: int, title: str, module: str, severity: str, detail: str,
                source: str | None, agent: str, now: datetime,
                github: int | None = None) -> Ticket:
    if severity not in SEVERITIES:
        raise Refused(f"severity is one of {', '.join(SEVERITIES)}, not {severity!r}")
    # ABSENT would read back as no value at all.
    if _one_line(title) in ("", ABSENT) or _one_line(module) in ("", ABSENT):
        raise Refused("a ticket needs a title and a module")
    if github is not None and github <= 0:
        raise Refused(f"github issue number must be positive, not {github!r}")
    ticket = Ticket(number=number, title=_one_line(title), module=_one_line(module),
                    severity=severity, state="open", opened=now,
                    due=now.date() + timedelta(days=DEADLINE_DAYS[severity]),
                    source=source, github=github, detail=detail.strip("\n") or "None")
    return _logged(ticket, agent, now, "opened")


def link_github(ticket: Ticket, agent: str, now: datetime, number: int) -> Ticket:
    """Associates |ticket| with GitHub Issue #|number|."""
    if number <= 0:
        raise Refused(f"github issue number must be positive, not {number!r}")
    if ticket.github == number:
        return ticket
    if ticket.github is not None:
        raise Refused(f"{ticket.name} is already linked to GitHub #{ticket.github}")
    return _logged(ticket, agent, now, "linked-github", f"#{number}", github=number)


def claim(ticket: Ticket, agent: str, now: datetime, *, worktree: str, branch: str) -> Ticket:
    _require(ticket, "open", "claimed")
    note = f"{branch} in {worktree}"
    if ticket.state == "claimed":
        why = lapse(ticket, now)
        if why is None:
            if ticket.owner == agent:
                raise Refused(f"{ticket.name} is already yours")
            raise _held(ticket)
        if ticket.owner != agent:
            note += f"; took over from {ticket.owner}: {why}"
    return _logged(ticket, agent, now, "claimed", note, state="claimed", owner=agent,
                   worktree=worktree, branch=branch, claimed=now)


def note(ticket: Ticket, agent: str, now: datetime, text: str) -> Ticket:
    _require(ticket, "claimed", "blocked")
    if ticket.state == "claimed":
        _require_owner(ticket, agent)
    return _logged(ticket, agent, now, "noted", _reason(text))


def failed_again(ticket: Ticket, agent: str, now: datetime, text: str) -> Ticket:
    """What a machine saw of a ticket's problem: no claim needed, and none renewed."""
    _require(ticket, "open", "claimed", "blocked")
    return _logged(ticket, agent, now, "failed-again", _reason(text))


# What a ticket nobody holds says about its holder.
_UNHELD = {"owner": None, "worktree": None, "branch": None, "claimed": None}


def release(ticket: Ticket, agent: str, now: datetime) -> Ticket:
    _require(ticket, "claimed")
    if ticket.owner != agent and lapse(ticket, now) is None:
        raise _held(ticket)
    return _logged(ticket, agent, now, "released", state="open", **_UNHELD)


def block(ticket: Ticket, agent: str, now: datetime, question: str) -> Ticket:
    _require_owner(ticket, agent)
    return _logged(ticket, agent, now, "blocked", _reason(question), state="blocked", **_UNHELD)


def unblock(ticket: Ticket, agent: str, now: datetime, answer: str) -> Ticket:
    _require(ticket, "blocked")
    return _logged(ticket, agent, now, "unblocked", _reason(answer), state="open")


def done(ticket: Ticket, agent: str, now: datetime, commit: str) -> Ticket:
    _require_owner(ticket, agent)
    return _logged(ticket, agent, now, "done", commit, state="done", closed=now, commit=commit)


def landed(ticket: Ticket, agent: str, now: datetime, commit: str, base: str) -> Ticket:
    """What a machine does when |commit| reaches |base|: `done`, whoever holds the ticket."""
    _require(ticket, "claimed")
    return _logged(ticket, agent, now, "done", f"{commit} landed on {base}", state="done",
                   closed=now, commit=commit)


def wontfix(ticket: Ticket, agent: str, now: datetime, reason: str) -> Ticket:
    _require(ticket, "open", "claimed", "blocked")
    return _logged(ticket, agent, now, "wontfix", _reason(reason), state="wontfix", closed=now)


def reopen(ticket: Ticket, agent: str, now: datetime, reason: str) -> Ticket:
    _require(ticket, *CLOSED)
    due = now.date() + timedelta(days=DEADLINE_DAYS[ticket.severity])
    return _logged(ticket, agent, now, "reopened", _reason(reason), state="open", due=due,
                   closed=None, commit=None, **_UNHELD)


def move_due(ticket: Ticket, agent: str, now: datetime, due: date, reason: str) -> Ticket:
    _require(ticket, "open", "claimed", "blocked")
    note_text = f"{ticket.due} to {due}: {_reason(reason)}"
    return _logged(ticket, agent, now, "due-moved", note_text, due=due)
