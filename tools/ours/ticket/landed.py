# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Close the claimed tickets whose fix is on the baseline.

    ./ours ticket landed             close them
    ./ours ticket landed --dry-run   say what would be closed, write nothing

A fix is a commit with the line `Ticket: T-0001`, written after the ticket was
last reopened, on the newest local baseline/* branch. The owner, the worktree
and the branch stay on the ticket, as after `done`. Only a claimed ticket is
closed; an open one with a fix there is only said, because nobody has answered
for it.

.githooks/post-commit and .githooks/post-merge run this after a commit or a
merge on a baseline branch. It reads the whole branch and not what the hook saw,
so a commit that got there without a hook, by `git update-ref` or a rebase, is
found by the next one.
"""
from __future__ import annotations

import argparse
import sys
from datetime import datetime
from pathlib import Path

from . import model, run as tickets, store

AGENT = "agents/git/landed"
# A git command waits for the hook. What it gives up on, the next hook closes.
HOOK_ATTEMPTS = 10


class Unchanged(Exception):
    """The ticket is not claimed any more, or no longer has a fix."""


def fix_of(ticket: model.Ticket, fixes: list[tickets.Fix]) -> tickets.Fix | None:
    """The newest of |fixes|, which are newest first, that is for |ticket|."""
    return next((fix for fix in fixes if fix.counts_for(ticket)), None)


def close(tree: store.Store, seen: model.Ticket, fixes: list[tickets.Fix], base: str,
          now: datetime) -> model.Ticket | None:
    """Closes the ticket that was |seen| claimed, or returns None when another
    agent changed that first."""
    def change(files):
        ticket = tickets.load(files, seen.number)
        fix = fix_of(ticket, fixes)
        if ticket.state != "claimed" or fix is None:
            raise Unchanged
        after = model.landed(ticket, AGENT, now, fix.commit, base)
        return tickets.written(files, after), tickets.message(after), after

    try:
        return tree.transact(change)
    except Unchanged:
        return None


def main(argv: list[str], now: datetime | None = None, cwd: Path | None = None) -> int:
    parser = argparse.ArgumentParser(prog="ours ticket landed", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dry-run", action="store_true", help="write nothing")
    parser.add_argument("--hook", action="store_true",
                        help="from a git hook: quiet when there is nothing to say, and soon gives up")
    args = parser.parse_args(argv)
    now = now or datetime.now().astimezone().replace(microsecond=0)
    cwd = cwd or Path.cwd()
    said = False
    try:
        tree = store.Store(cwd, HOOK_ATTEMPTS) if args.hook else store.Store(cwd)
        everything = tickets.tickets(tree.read())
        base, fixes = tickets.baseline_fixes(cwd)
        for ticket in everything:
            fix = fix_of(ticket, fixes)
            if fix is None or ticket.state not in ("open", "claimed"):
                continue
            where = f"{fix.commit[:9]} on {base} is its fix"
            if ticket.state == "open":
                line = f"{ticket.name} is open, and {where}: {ticket.title}"
            elif args.dry_run:
                line = f"{ticket.name} would be done, {where}: {ticket.title}"
            elif close(tree, ticket, fixes, base, now):
                line = f"{ticket.name} done, {where}: {ticket.title}"
            else:
                continue
            print(f"ticket: {line}")
            said = True
    except (model.Refused, model.RecordError, store.StoreError, OSError) as error:
        print(f"ticket: landed fixes were not all recorded: {error}", file=sys.stderr)
        return 1
    if not said and not args.hook:
        print("landed: nothing to close")
    return 0
