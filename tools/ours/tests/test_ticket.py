#!/usr/bin/env python3
"""`./ours ticket` (.agents/tasks/ticket-system/DESIGN.md)."""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from datetime import date, datetime, timedelta, timezone
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.common.gitdiff import git_env  # noqa: E402
from ours.ticket import model, store  # noqa: E402

EXAMPLE = """\
id: T-0001
title: nvme driver reads never-written blocks of a fresh disk as BadState
module: driver/nvme
severity: High
state: claimed
opened: 2026-12-25T14:00:00+08:00
due: 2026-12-28
owner: agents/claude/fadcc1d8
worktree: ~/ours/.worktrees/fix-nvme-dealloc
branch: fix/T-0001
claimed: 2026-12-25T14:02:00+08:00
closed: -
commit: -
source: -

## Detail

Symptom, Cause, Change, Reference, Acceptance.

## Log

- 2026-12-25T14:00:00+08:00 agents/claude/fadcc1d8 opened
- 2026-12-25T14:02:00+08:00 agents/claude/fadcc1d8 claimed: fix/T-0001: see the note
"""


class Record(unittest.TestCase):
    def test_a_record_reads_and_writes_back_unchanged(self):
        ticket = model.parse(EXAMPLE, "T/0001.md")
        self.assertEqual((ticket.name, ticket.severity, ticket.closed), ("T-0001", "High", None))
        self.assertEqual(ticket.log[1].note, "fix/T-0001: see the note")
        self.assertEqual(model.render(ticket), EXAMPLE)

    def test_headings_inside_the_detail_stay_in_it(self):
        detail = "## Log\n\nquoted from a report\n\n## Detail"
        text = EXAMPLE.replace("Symptom, Cause, Change, Reference, Acceptance.", detail)
        self.assertEqual(model.parse(text, "T/0001.md").detail, detail)

    def test_a_missing_field_is_refused_by_file_name(self):
        with self.assertRaisesRegex(model.RecordError, "T/0001.md.*severity"):
            model.parse(EXAMPLE.replace("severity: High\n", ""), "T/0001.md")

    def test_an_unknown_severity_or_state_is_refused(self):
        for old, new in (("severity: High", "severity: Urgent"), ("state: claimed", "state: asleep")):
            with self.assertRaisesRegex(model.RecordError, new.split()[1]):
                model.parse(EXAMPLE.replace(old, new), "T/0001.md")

    def test_a_log_line_that_cannot_be_read_is_refused(self):
        with self.assertRaisesRegex(model.RecordError, "log"):
            model.parse(EXAMPLE + "- yesterday somebody did something\n", "T/0001.md")


ME, OTHER = "agents/claude/me", "agents/codex/other"
ZONE = timezone(timedelta(hours=8))
START = datetime(2026, 12, 25, 14, 0, tzinfo=ZONE)
HOUR, DAY = timedelta(hours=1), timedelta(days=1)


def opened(severity="Medium", at=START):
    return model.open_ticket(1, "a title", "mm", severity, "", None, ME, at)


def claimed(by=ME, severity="Medium", at=START):
    return model.claim(opened(severity), by, at, worktree="~/w", branch="fix/x")


def fixtures():
    """A ticket in each state ME can find one in, and the time it is looked at."""
    now = START + HOUR
    return {
        "open": (opened(), now),
        "mine": (claimed(ME), now),
        "theirs": (claimed(OTHER), now),
        "lapsed": (claimed(OTHER), START + 49 * HOUR),
        "blocked": (model.block(claimed(), ME, START, "which way?"), now),
        "done": (model.done(claimed(), ME, START, "abc123"), now),
        "wontfix": (model.wontfix(opened(), ME, START, "not a fault"), now),
    }


COMMANDS = {
    "claim": lambda t, now: model.claim(t, ME, now, worktree="~/w2", branch="fix/y"),
    "note": lambda t, now: model.note(t, ME, now, "looked"),
    "release": lambda t, now: model.release(t, ME, now),
    "block": lambda t, now: model.block(t, ME, now, "which way?"),
    "unblock": lambda t, now: model.unblock(t, ME, now, "this way"),
    "done": lambda t, now: model.done(t, ME, now, "abc123"),
    "wontfix": lambda t, now: model.wontfix(t, ME, now, "not a fault"),
    "reopen": lambda t, now: model.reopen(t, ME, now, "it is back"),
    "due": lambda t, now: model.move_due(t, ME, now, date(2027, 1, 30), "waits for a part"),
}

# The state each command leaves, None where it is refused.
TABLE = {
    #          open       mine       theirs     lapsed     blocked    done    wontfix
    "claim":   ("claimed", None,      None,      "claimed", None,      None,   None),
    "note":    (None,      "claimed", None,      None,      "blocked", None,   None),
    "release": (None,      "open",    None,      "open",    None,      None,   None),
    "block":   (None,      "blocked", None,      None,      None,      None,   None),
    "unblock": (None,      None,      None,      None,      "open",    None,   None),
    "done":    (None,      "done",    None,      None,      None,      None,   None),
    "wontfix": ("wontfix", "wontfix", "wontfix", "wontfix", "wontfix", None,   None),
    "reopen":  (None,      None,      None,      None,      None,      "open", "open"),
    "due":     ("open",    "claimed", "claimed", "claimed", "blocked", None,   None),
}


class Transitions(unittest.TestCase):
    def test_every_command_in_every_state(self):
        for command, row in TABLE.items():
            for (name, (ticket, now)), expected in zip(fixtures().items(), row):
                with self.subTest(command=command, state=name):
                    if expected is None:
                        with self.assertRaises(model.Refused):
                            COMMANDS[command](ticket, now)
                    else:
                        after = COMMANDS[command](ticket, now)
                        self.assertEqual(after.state, expected)
                        self.assertEqual(model.parse(model.render(after), "t"), after)

    def test_a_refusal_says_who_holds_the_ticket(self):
        with self.assertRaisesRegex(model.Refused, "T-0001 is held by agents/codex/other"):
            model.claim(claimed(OTHER), ME, START + HOUR, worktree="~/w", branch="b")

    def test_an_owner_is_agents_tool_session(self):
        for bad in ("claude", "agents/claude", "agents/claude/a b", "agents//x"):
            with self.subTest(owner=bad), self.assertRaisesRegex(model.Refused, "agents/<tool>"):
                model.claim(opened(), bad, START, worktree="~/w", branch="b")

    def test_a_claim_records_where_and_when_and_release_forgets_it(self):
        ticket = claimed()
        self.assertEqual((ticket.owner, ticket.worktree, ticket.branch, ticket.claimed),
                         (ME, "~/w", "fix/x", START))
        self.assertIn("fix/x in ~/w", ticket.log[-1].note)
        released = model.release(ticket, ME, START + HOUR)
        self.assertEqual((released.owner, released.worktree, released.branch, released.claimed),
                         (None, None, None, None))

    def test_done_keeps_who_where_and_when(self):
        ticket = model.done(claimed(), ME, START + HOUR, "abc123")
        self.assertEqual((ticket.owner, ticket.branch, ticket.claimed, ticket.closed, ticket.commit),
                         (ME, "fix/x", START, START + HOUR, "abc123"))

    def test_text_is_kept_on_one_line(self):
        ticket = model.note(claimed(), ME, START, "first\nsecond")
        self.assertEqual(ticket.log[-1].note, "first second")

    def test_reopen_starts_a_new_deadline_under_the_same_number(self):
        done = model.done(claimed(severity="High"), ME, START, "abc123")
        ticket = model.reopen(done, OTHER, START + 30 * DAY, "back again")
        self.assertEqual((ticket.number, ticket.due, ticket.commit, ticket.closed, ticket.owner),
                         (1, date(2027, 1, 27), None, None, None))
        self.assertEqual(model.reopened_at(ticket), START + 30 * DAY)


class Deadline(unittest.TestCase):
    def test_the_severity_sets_it(self):
        self.assertEqual([opened(s).due for s in model.SEVERITIES],
                         [date(2026, 12, 28), date(2027, 1, 8), date(2027, 2, 23)])

    def test_overdue_from_the_day_after(self):
        ticket = opened("High")
        self.assertFalse(model.overdue(ticket, datetime(2026, 12, 28, 23, 59, tzinfo=ZONE)))
        self.assertTrue(model.overdue(ticket, datetime(2026, 12, 29, 0, 0, tzinfo=ZONE)))
        self.assertFalse(model.overdue(model.wontfix(ticket, ME, START, "no"), START + 99 * DAY))

    def test_a_claim_lapses_after_48_hours_without_the_owner(self):
        ticket = claimed()
        self.assertIsNone(model.lapse(ticket, START + 48 * HOUR - timedelta(seconds=1)))
        self.assertIn("48 hours", model.lapse(ticket, START + 48 * HOUR))

    def test_only_the_owner_renews_it(self):
        ticket = model.note(claimed(), ME, START + 40 * HOUR, "still on it")
        self.assertIsNone(model.lapse(ticket, START + 80 * HOUR))
        ticket = model.move_due(claimed(), OTHER, START + 40 * HOUR, date(2027, 1, 30), "why")
        self.assertIsNotNone(model.lapse(ticket, START + 49 * HOUR))

    def test_the_deadline_ends_a_claim_made_before_it_once(self):
        after = START + 4 * DAY  # one day past a High ticket's deadline
        held = model.note(claimed(severity="High"), ME, after - HOUR, "nearly")
        self.assertIn("deadline", model.lapse(held, after))
        taken = model.claim(held, OTHER, after, worktree="~/o", branch="fix/o")
        self.assertIn("took over from agents/claude/me", taken.log[-1].note)
        self.assertIsNone(model.lapse(taken, after + 47 * HOUR))
        self.assertIsNotNone(model.lapse(taken, after + 48 * HOUR))

    def test_the_owner_of_a_lapsed_claim_keeps_working_or_claims_again(self):
        late = START + 49 * HOUR
        self.assertEqual(model.done(claimed(), ME, late, "abc123").state, "done")
        again = model.claim(claimed(), ME, late, worktree="~/w", branch="fix/x")
        self.assertIsNone(model.lapse(again, late))

class Repository(unittest.TestCase):
    """A repository with a second worktree, as two agents see it."""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name).resolve()
        self.repo, self.other = self.base / "repo", self.base / "other"
        self.git("init", "-q", "-b", "main", str(self.repo), cwd=self.base)
        for key, value in (("user.name", "t"), ("user.email", "t@example.invalid"),
                           ("commit.gpgsign", "false")):
            self.git("config", key, value)
        self.git("commit", "-q", "--allow-empty", "-m", "start")
        self.git("worktree", "add", "-q", "-b", "side", str(self.other))

    def git(self, *args, cwd=None, env=None):
        return subprocess.run(["git", *args], cwd=cwd or self.repo, check=True, text=True,
                              capture_output=True, env={**git_env(), **(env or {})}).stdout


def append(files):
    """A change that takes the next number."""
    number = int(files.get("NEXT", "1"))
    return {f"T/{number:04d}.md": f"number {number}\n", "NEXT": f"{number + 1}\n"}, "add", number


class Storage(Repository):
    def test_concurrent_writers_each_get_a_number(self):
        trees = [self.repo, self.other] * 20
        with ThreadPoolExecutor(8) as pool:
            numbers = list(pool.map(lambda tree: store.Store(tree).transact(append), trees))
        self.assertEqual(sorted(numbers), list(range(1, 41)))
        self.assertEqual(store.Store(self.repo).read(), store.Store(self.other).read())
        for tree in (self.repo, self.other):
            self.assertEqual(self.git("status", "--porcelain", cwd=tree), "")

    def test_a_lost_race_runs_the_change_again_on_the_new_tip(self):
        seen = []

        def change(files):
            if not seen:
                store.Store(self.other).transact(append)
            seen.append(files)
            return append(files)

        self.assertEqual(store.Store(self.repo).transact(change), 2)
        self.assertEqual([sorted(files) for files in seen], [[], ["NEXT", "T/0001.md"]])

    def test_a_refusal_writes_nothing(self):
        def change(files):
            raise model.Refused("no")

        with self.assertRaises(model.Refused):
            store.Store(self.repo).transact(change)
        self.assertEqual(self.git("branch", "--list", "tickets"), "")

    def test_text_outside_ascii_comes_back(self):
        store.Store(self.repo).transact(lambda files: ({"T/中.md": "原因：无\n"}, "开单", None))
        self.assertEqual(store.Store(self.other).read(), {"T/中.md": "原因：无\n"})

    def test_a_left_over_lock_ends_in_an_error_naming_it(self):
        (self.repo / ".git/refs/heads/tickets.lock").write_text("")
        with self.assertRaisesRegex(store.StoreError, "tickets.lock"):
            store.Store(self.other, attempts=3).transact(append)

    def test_a_checked_out_branch_is_not_written(self):
        store.Store(self.repo).transact(append)
        self.git("worktree", "add", "-q", str(self.base / "looking"), "tickets")
        with self.assertRaisesRegex(store.StoreError, "checked out.*looking"):
            store.Store(self.repo).transact(append)

if __name__ == "__main__":
    unittest.main()
