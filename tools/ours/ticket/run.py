# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Numbered, claimable problem tickets, shared by every worktree.

    ./ours ticket list [--all]      overdue first, then what waits on you
    ./ours ticket show T-0001
    ./ours ticket new --title T --module M --severity S [--detail FILE]
    ./ours ticket claim T-0001      take it: this worktree and branch
    ./ours ticket note T-0001 "..." progress; keeps the claim
    ./ours ticket release T-0001
    ./ours ticket block T-0001 "the question for the user"
    ./ours ticket unblock T-0001 "the answer"
    ./ours ticket wontfix T-0001 --reason "..."     the user's call
    ./ours ticket reopen T-0001 --reason "..."
    ./ours ticket due T-0001 2027-01-10 --reason "..."     the user's call

A command that changes a ticket needs to know who you are: --agent
agents/<tool>/<session>, or OURS_AGENT. A claim another agent has not touched
for 48 hours, or one the deadline passed under, can be claimed over.

The tickets are files on the `tickets` branch, which nobody checks out.
Design: .agents/tasks/ticket-system/DESIGN.md.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from datetime import date, datetime
from pathlib import Path

from ..common.gitdiff import git_env
from . import model, store

# What each command that changes a ticket does to it. |args| is the parsed
# command line, |args.here| the worktree and branch of a claim.
CHANGES = {
    "claim": lambda t, a: model.claim(t, a.agent, a.now, **a.here),
    "note": lambda t, a: model.note(t, a.agent, a.now, a.text),
    "release": lambda t, a: model.release(t, a.agent, a.now),
    "block": lambda t, a: model.block(t, a.agent, a.now, a.text),
    "unblock": lambda t, a: model.unblock(t, a.agent, a.now, a.text),
    "wontfix": lambda t, a: model.wontfix(t, a.agent, a.now, a.reason),
    "reopen": lambda t, a: model.reopen(t, a.agent, a.now, a.reason),
    "due": lambda t, a: model.move_due(t, a.agent, a.now, a.date, a.reason),
}


def git(*args: str, cwd: Path) -> str:
    """What git prints, or "" when it fails."""
    done = subprocess.run(["git", *args], cwd=cwd, env=git_env(), capture_output=True, text=True)
    return done.stdout.strip() if done.returncode == 0 else ""


def checkout(cwd: Path) -> dict[str, str]:
    """Where a claim is being worked on: the worktree of |cwd| and its branch."""
    top = git("rev-parse", "--show-toplevel", cwd=cwd)
    branch = git("symbolic-ref", "--quiet", "--short", "HEAD", cwd=cwd)
    if not top or not branch:
        raise model.Refused("a claim names a branch, and HEAD here is detached: "
                            "switch to the branch you will fix it on")
    # From ~, so that a pushed tickets branch carries no user name.
    path, home = Path(top).resolve(), Path.home().resolve()
    if path.is_relative_to(home):
        top = f"~/{path.relative_to(home).as_posix()}"
    return {"worktree": top, "branch": branch}


def ticket_number(text: str) -> int:
    match = re.fullmatch(r"(?:[Tt]-)?(\d+)", text)
    if not match:
        raise model.Refused(f"not a ticket: {text!r}; write T-0001")
    return int(match.group(1))


def file_of(number: int) -> str:
    return f"T/{number:04d}.md"


def load(files: dict[str, str], number: int) -> model.Ticket:
    path = file_of(number)
    if path not in files:
        raise model.Refused(f"there is no ticket {model.ticket_name(number)}")
    return model.parse(files[path], path)


def tickets(files: dict[str, str]) -> list[model.Ticket]:
    found = [model.parse(text, path) for path, text in files.items() if path.startswith("T/")]
    return sorted(found, key=lambda ticket: ticket.number)


def board(all_tickets: list[model.Ticket]) -> str:
    """BOARD.md, for a reader who has only the branch."""
    lines = ["# Tickets", "", "Written by `./ours ticket`; do not edit.", "",
             "| Ticket | Severity | State | Due | Owner | Module | Title |",
             "|---|---|---|---|---|---|---|"]
    for ticket in all_tickets:
        cells = (ticket.name, ticket.severity, ticket.state, str(ticket.due),
                 ticket.owner or model.ABSENT, ticket.module, ticket.title)
        lines.append("| " + " | ".join(cell.replace("|", "\\|") for cell in cells) + " |")
    return "\n".join(lines) + "\n"


def written(files: dict[str, str], ticket: model.Ticket) -> dict[str, str]:
    """The files that change when |ticket| becomes this."""
    after = {**files, file_of(ticket.number): model.render(ticket)}
    return {file_of(ticket.number): after[file_of(ticket.number)], "BOARD.md": board(tickets(after))}


def message(ticket: model.Ticket) -> str:
    entry = ticket.log[-1]
    return f"{ticket.name} {entry.action} by {entry.agent}\n"


def new(tree: store.Store, args: argparse.Namespace) -> None:
    detail = Path(args.detail).read_text() if args.detail else ""

    def change(files):
        number = int(files.get("NEXT", "1"))
        if file_of(number) in files:
            raise model.Refused(f"NEXT says {number}, but {file_of(number)} exists; "
                                "a number is never used twice, so NEXT has to be put right")
        ticket = model.open_ticket(number, args.title, args.module, args.severity, detail,
                                   None, args.agent, args.now)
        return {**written(files, ticket), "NEXT": f"{number + 1}\n"}, message(ticket), ticket

    ticket = tree.transact(change)
    print(f"{ticket.name} opened, due {ticket.due}")


def change_ticket(tree: store.Store, args: argparse.Namespace) -> None:
    number = ticket_number(args.ticket)
    if args.command == "claim":
        args.here = checkout(args.cwd)

    def change(files):
        ticket = CHANGES[args.command](load(files, number), args)
        return written(files, ticket), message(ticket), ticket

    ticket = tree.transact(change)
    held = f", held by {ticket.owner} on {ticket.branch}" if ticket.owner else ""
    print(f"{ticket.name} {ticket.state}{held}, due {ticket.due}")


def marks(ticket: model.Ticket, now: datetime) -> str:
    found = [name for name, on in (("overdue", model.overdue(ticket, now)),
                                   ("lapsed", model.lapse(ticket, now))) if on]
    return ",".join(found)


def rows(shown: list[model.Ticket], now: datetime) -> list[str]:
    table = [(t.name, t.severity, t.state, str(t.due), marks(t, now) or model.ABSENT,
              t.owner or model.ABSENT, t.module, t.title) for t in shown]
    widths = [max(map(len, column)) for column in zip(*table)]
    return ["  ".join(cell.ljust(width) for cell, width in zip(row, widths)).rstrip()
            for row in table]


def urgency(ticket: model.Ticket, now: datetime) -> tuple:
    return (not model.overdue(ticket, now), model.SEVERITIES.index(ticket.severity),
            ticket.due, ticket.number)


def show_list(tree: store.Store, args: argparse.Namespace) -> None:
    everything = tickets(tree.read())
    ordered = sorted(everything, key=lambda ticket: urgency(ticket, args.now))
    live = [t for t in ordered if t.state in ("open", "claimed")]
    blocked = [t for t in ordered if t.state == "blocked"]
    closed = [t for t in everything if t.state in model.CLOSED] if args.all else []
    if not live and not blocked and not closed:
        print("no open tickets")
        return
    for line in rows(live, args.now) if live else []:
        print(line)
    if blocked:
        print("waiting on you:")
        for ticket, line in zip(blocked, rows(blocked, args.now)):
            print(line)
            print(f"    {next(e.note for e in reversed(ticket.log) if e.action == 'blocked')}")
    if closed:
        print("closed:")
        for line in rows(closed, args.now):
            print(line)


def show(tree: store.Store, args: argparse.Namespace) -> None:
    ticket = load(tree.read(), ticket_number(args.ticket))
    print(model.render(ticket), end="")
    if model.overdue(ticket, args.now):
        print(f"\noverdue: it was due {ticket.due}")
    if why := model.lapse(ticket, args.now):
        print(f"\nlapsed: {why}; another agent may claim it")


def parser() -> argparse.ArgumentParser:
    top = argparse.ArgumentParser(prog="ours ticket", description=__doc__,
                                  formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = top.add_subparsers(dest="command", required=True)
    agent = argparse.ArgumentParser(add_help=False)
    agent.add_argument("--agent", default=os.environ.get("OURS_AGENT", ""),
                       help="who you are, agents/<tool>/<session> (default: OURS_AGENT)")

    listing = commands.add_parser("list", help="the tickets still open")
    listing.add_argument("--all", action="store_true", help="closed ones too")
    commands.add_parser("show", help="one ticket and its history").add_argument("ticket")

    opening = commands.add_parser("new", parents=[agent], help="open a ticket")
    opening.add_argument("--title", required=True)
    opening.add_argument("--module", required=True)
    opening.add_argument("--severity", required=True, choices=model.SEVERITIES)
    opening.add_argument("--detail", metavar="FILE", help="symptom, cause, change, acceptance")

    for name in CHANGES:
        command = commands.add_parser(name, parents=[agent])
        command.add_argument("ticket")
        if name == "due":
            command.add_argument("date", type=date.fromisoformat, help="YYYY-MM-DD")
        if name in ("note", "block", "unblock"):
            command.add_argument("text")
        if name in ("wontfix", "reopen", "due"):
            command.add_argument("--reason", required=True)
    return top


def main(argv: list[str], now: datetime | None = None, cwd: Path | None = None) -> int:
    args = parser().parse_args(argv)
    args.now = now or datetime.now().astimezone().replace(microsecond=0)
    args.cwd = cwd or Path.cwd()
    try:
        if args.command in ("new", *CHANGES) and not args.agent:
            raise model.Refused("say who you are: --agent agents/<tool>/<session>, or OURS_AGENT")
        tree = store.Store(args.cwd)
        if args.command == "new":
            new(tree, args)
        elif args.command == "list":
            show_list(tree, args)
        elif args.command == "show":
            show(tree, args)
        else:
            change_ticket(tree, args)
    except (model.Refused, model.RecordError, store.StoreError, OSError) as error:
        print(f"ticket: {error}", file=sys.stderr)
        return 1
    return 0
