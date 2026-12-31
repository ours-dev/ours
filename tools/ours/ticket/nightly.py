# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""Tickets for what failed in the nightly CI runs.

    ./ours ticket nightly             the failed runs not looked at yet
    ./ours ticket nightly --dry-run   say what would be recorded, write nothing

One ticket a failing kernel test, by its name. A test some ticket names already
gets a line in that ticket's log: the newest ticket still open with the name in
its title, else in its text if it is about the kernel. A done ticket is reopened when the run had its fix,
and left alone when it did not; a wontfix one is left alone. A profile that
fails outside its kernel tests, and a job that fails outside its profiles, are
each a ticket of their own. A run that left no log, because GitHub never gave it
a machine, is only said: nothing here can fix it.

It runs here and not in the workflow because the tickets branch is not on
origin. It reads the runs of the last 7 days with `gh`, each once: the last one
read is kept in .git/ours-nightly.json, and a failure a ticket already has from
that run is not recorded again, so losing the file costs only time.
.claude/settings.json runs it when a session starts, at most once an hour.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from dataclasses import dataclass
from datetime import datetime, timedelta
from pathlib import Path
from typing import Callable

from ours import ROOT, ci
from . import model, run as tickets, store

AGENT = "agents/ci/nightly"
STATE = "ours-nightly.json"
WINDOW = timedelta(days=7)
HOOK_EVERY = timedelta(hours=1)
GH_TIMEOUT = 20  # seconds for one call: a session waits for the hook
FAILED = ("failure", "timed_out", "startup_failure")

STAMP = re.compile(r"^\ufeff?\d{4}-\d\d-\d\dT[\d:.]+Z ")
VERDICT = re.compile(r"^(\S+)\s+(PASS|FAIL)\b\s*(.*)$")
TEST = re.compile(r"ktest: FAIL (\S+) (?:\.\./)*(\S+:\d+): (.*)$")
COUNT = re.compile(r"\b(\d+) failed\b")
ERROR = "##[error]"

Gh = Callable[..., str]


class NightlyError(RuntimeError):
    """GitHub could not be asked."""


class NoLog(NightlyError):
    """The run ended without one."""


class Recorded(Exception):
    """There is nothing to write about this failure."""


@dataclass(frozen=True)
class Run:
    number: int
    commit: str
    created: datetime
    status: str
    conclusion: str
    url: str


@dataclass(frozen=True)
class Failure:
    key: str      # what a ticket has to name to be about it
    where: str    # the profile, or "job"
    symptom: str
    is_test: bool = False


def gh(*args: str) -> str:
    try:
        done = subprocess.run(["gh", *args], cwd=ROOT, capture_output=True, encoding="utf-8",
                              errors="replace", timeout=GH_TIMEOUT)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise NightlyError(f"gh {' '.join(args[:2])}: {error}") from error
    if done.returncode and "log not found" in done.stderr:
        raise NoLog("it left no log")
    if done.returncode:
        raise NightlyError(f"gh {' '.join(args[:2])}: {(done.stderr.strip().splitlines() or ['failed'])[-1]}")
    return done.stdout


def list_runs(ask: Gh) -> list[Run]:
    """The scheduled runs, oldest first."""
    listed = json.loads(ask("run", "list", "--workflow", "nightly.yaml", "--event", "schedule",
                            "--limit", "20", "--json",
                            "databaseId,headSha,createdAt,status,conclusion,url"))
    runs = [Run(entry["databaseId"], entry["headSha"],
                datetime.fromisoformat(entry["createdAt"].replace("Z", "+00:00")),
                entry["status"], entry["conclusion"], entry["url"]) for entry in listed]
    return sorted(runs, key=lambda each: each.number)


def failures(log: str, profiles: tuple[str, ...]) -> list[Failure]:
    """What failed in a run's |log|, as `gh run view --log` prints it. A profile
    prints its steps' verdicts, then `./ours ci` prints the profile's own."""
    found: list[Failure] = []
    tests: dict[str, str] = {}
    steps: list[tuple[str, str]] = []
    errors: list[str] = []
    failed_profile = False
    for raw in log.splitlines():
        line = STAMP.sub("", raw.split("\t", 2)[-1])
        if ERROR in line:
            errors.append(line.split(ERROR, 1)[1].strip())
        elif match := TEST.search(line):
            name, place, text = match.groups()
            tests.setdefault(name, f"{place}: {text.strip()}")
        elif match := VERDICT.match(line):
            name, verdict, detail = match.groups()
            if name not in profiles:
                if verdict == "FAIL":
                    steps.append((name, detail))
                continue
            if verdict == "FAIL":
                failed_profile = True
                found += [Failure(test, name, symptom, is_test=True) for test, symptom in tests.items()]
                # The log names at most ten; the rest must not go unsaid.
                other = [f"{step} FAIL {text}" for step, text in steps
                         if step != "ktest" or not tests
                         or int((COUNT.search(text) or [0, 0])[1]) > len(tests)]
                if other or not tests:
                    found.append(Failure(f"Nightly {name} fails", name, "; ".join(other) or f"{name} FAIL {detail}"))
            tests, steps = {}, []
    if not failed_profile:
        # Killed in the middle of a profile, its tests have no verdict after them.
        found += [Failure(test, "job", symptom, is_test=True) for test, symptom in tests.items()]
        found.append(Failure("Nightly job fails", "job",
                             "; ".join(errors[-3:]) or "the log holds no verdict and no error"))
    return found


def matching(everything: list[model.Ticket], key: str) -> model.Ticket | None:
    """The ticket about |key|: one still open before a closed one, one with it
    in the title before one with it in the text, a newer one before an older.
    The text of a ticket about something else, such as a tool, only quotes it."""
    name = re.compile(rf"(?<![\w.]){re.escape(key)}(?!\w)")
    found = [ticket for ticket in everything if name.search(ticket.title)
             or (ticket.module.split("/")[0] == "kernel" and name.search(ticket.detail))]
    return max(found, default=None,
               key=lambda t: (t.state not in model.CLOSED, bool(name.search(t.title)), t.number))


def detail(failure: Failure, run: Run) -> str:
    again = (f"./ours test --profile {failure.where} '{failure.key}' --repeat 20"
             if failure.is_test and failure.where != "job" else "./ours ci nightly")
    return (f"Symptom: {failure.key} in the nightly run {run.number} ({failure.where}) "
            f"on {run.commit[:9]}: {failure.symptom}\n{run.url}\n\n"
            "Cause: not investigated; opened from the run's log.\n\n"
            f"Change: find the cause; `{again}` runs it here.\n\n"
            "Acceptance: the cause is fixed and a nightly run passes it.")


def record(files: dict[str, str], failure: Failure, run: Run, had_fix: Callable[[model.Ticket], bool],
           now: datetime) -> tuple[dict[str, str], str, str]:
    """The change to the ticket |files| that records |failure| of |run|."""
    everything = tickets.tickets(files)
    ticket = matching(everything, failure.key)
    if ticket is None:
        title = f"{failure.key} fails in the nightly run" if failure.is_test else failure.key
        updates, message, opened = tickets.opening(files, title, "kernel" if failure.where != "job" else "ci",
                                                   "Medium", detail(failure, run), None, AGENT, now)
        return updates, message, f"{opened.name} opened: {opened.title}"
    note = f"{failure.key} failed in nightly run {run.number} ({failure.where}) on {run.commit[:9]}: {failure.symptom}"
    head = f"{failure.key} failed in nightly run {run.number} "
    if any(head in entry.note for entry in ticket.log) or f"nightly run {run.number} " in ticket.detail:
        raise Recorded
    if ticket.state == "wontfix" or (ticket.state == "done" and not had_fix(ticket)):
        raise Recorded
    if ticket.state == "done":
        after, did = model.reopen(ticket, AGENT, now, note), "reopened"
    else:
        after, did = model.failed_again(ticket, AGENT, now, note), "failed again"
    return tickets.written(files, after), tickets.message(after), f"{after.name} {did}: {failure.key}"


def fixes_in(commit: str, cwd: Path) -> Callable[[model.Ticket], bool]:
    """Whether the tree of |commit| had a ticket's fix. A commit that is not in
    this clone answers no."""
    log = tickets.git("log", "-E", "--grep=^Ticket: T-[0-9]+", "--format=%x00%H%n%aI%n%B", commit, "--", cwd=cwd)
    fixes = [tickets.parse_fix(*entry.split("\n", 2)) for entry in log.split("\0") if entry]
    return lambda ticket: any(fix.counts_for(ticket) for fix in fixes)


def collect(tree: store.Store, last: int, now: datetime, ask: Gh, cwd: Path,
            dry_run: bool) -> tuple[int, list[str], str]:
    """Records the runs after |last|, oldest first. Returns the last one read,
    what was recorded and why it stopped early, if it did."""
    profiles = tuple(name for name, _ in ci.NIGHTLY)
    said: list[str] = []
    files = tree.read()  # what a dry run changes instead of the branch
    try:
        for run in list_runs(ask):
            if run.number <= last or now - run.created > WINDOW:
                continue
            if run.status != "completed":
                break
            if run.conclusion in FAILED:
                try:
                    log = ask("run", "view", str(run.number), "--log")
                except NoLog:
                    said.append(f"run {run.number} left no log: {run.url}")
                    last = run.number
                    continue
                had_fix = fixes_in(run.commit, cwd)
                for failure in failures(log, profiles):
                    def change(current, failure=failure):
                        return record(current, failure, run, had_fix, now)
                    try:
                        if dry_run:
                            updates, _, line = change(files)
                            files.update(updates)
                        else:
                            line = tree.transact(change)
                        said.append(line)
                    except Recorded:
                        pass
            last = run.number
    except (NightlyError, ValueError, KeyError) as error:
        return last, said, str(error)
    return last, said, ""


def main(argv: list[str], ask: Gh = gh, now: datetime | None = None, cwd: Path | None = None) -> int:
    parser = argparse.ArgumentParser(prog="ours ticket nightly", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dry-run", action="store_true", help="write nothing")
    parser.add_argument("--claude-hook", action="store_true",
                        help="Claude Code SessionStart: at most once an hour, and quiet when nothing is new")
    args = parser.parse_args(argv)
    now = now or datetime.now().astimezone().replace(microsecond=0)
    cwd = cwd or Path.cwd()
    common = tickets.git("rev-parse", "--path-format=absolute", "--git-common-dir", cwd=cwd)
    if not common:
        print("nightly: not in a git repository", file=sys.stderr)
        return 1
    path = Path(common) / STATE
    try:
        state = json.loads(path.read_text(encoding="utf-8"))
        last, checked = int(state["last"]), datetime.fromisoformat(state["checked"])
    except (OSError, ValueError, KeyError, TypeError):
        last, checked = 0, None
    if args.claude_hook and checked and now - checked < HOOK_EVERY:
        return 0
    try:
        last, said, stopped = collect(store.Store(cwd), last, now, ask, cwd, args.dry_run)
    except (model.Refused, model.RecordError, store.StoreError) as error:
        said, stopped = [], str(error)
    if not args.dry_run:
        # Also after a failure, so that no session waits for it again this hour.
        path.write_text(json.dumps({"last": last, "checked": now.isoformat()}), encoding="utf-8")
    if stopped:
        said.append(f"not every nightly run was read: {stopped}")
    if args.claude_hook:
        if said:
            print(json.dumps({"systemMessage": "Nightly CI: " + "; ".join(said)}))
        return 0
    print("\n".join(said) or "nightly: nothing new")
    return 1 if stopped else 0
