#!/usr/bin/env python3
"""`./ours ticket` (docs/design/261225/ticket-system.md)."""
from __future__ import annotations

import contextlib
import io
import os
import subprocess
import sys
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from datetime import date, datetime, timedelta, timezone
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.common.gitdiff import git_env  # noqa: E402
from ours.ticket import model, run, store  # noqa: E402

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
    "failed-again": lambda t, now: model.failed_again(t, ME, now, "seen in CI"),
    "release": lambda t, now: model.release(t, ME, now),
    "block": lambda t, now: model.block(t, ME, now, "which way?"),
    "unblock": lambda t, now: model.unblock(t, ME, now, "this way"),
    "done": lambda t, now: model.done(t, ME, now, "abc123"),
    "landed": lambda t, now: model.landed(t, ME, now, "abc123", "baseline/x"),
    "wontfix": lambda t, now: model.wontfix(t, ME, now, "not a fault"),
    "reopen": lambda t, now: model.reopen(t, ME, now, "it is back"),
    "due": lambda t, now: model.move_due(t, ME, now, date(2027, 1, 30), "waits for a part"),
}

# The state each command leaves, None where it is refused.
TABLE = {
    #          open       mine       theirs     lapsed     blocked    done    wontfix
    "claim":   ("claimed", None,      None,      "claimed", None,      None,   None),
    "note":    (None,      "claimed", None,      None,      "blocked", None,   None),
    "failed-again": ("open", "claimed", "claimed", "claimed", "blocked", None, None),
    "release": (None,      "open",    None,      "open",    None,      None,   None),
    "block":   (None,      "blocked", None,      None,      None,      None,   None),
    "unblock": (None,      None,      None,      None,      "open",    None,   None),
    "done":    (None,      "done",    None,      None,      None,      None,   None),
    "landed":  (None,      "done",    "done",    "done",    None,      None,   None),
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

    def test_a_title_or_module_that_reads_as_absent_is_refused(self):
        for title, module in ((model.ABSENT, "mm"), ("t", f" {model.ABSENT} ")):
            with self.subTest(title=title, module=module), self.assertRaises(model.Refused):
                model.open_ticket(1, title, module, "Low", "", None, ME, START)

    def test_a_refusal_says_what_to_do_first(self):
        with self.assertRaisesRegex(model.Refused, "claim` it first"):
            model.block(opened(), ME, START, "which way?")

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

class CommandLine(Repository):
    """Running `./ours ticket` here, in the repository."""

    def ticket(self, *argv, agent=ME, now=START, cwd=None):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err), \
                mock.patch.dict(os.environ, {"OURS_AGENT": agent}):
            status = run.main(list(argv), now=now, cwd=cwd or self.repo)
        return status, out.getvalue(), err.getvalue()

    def ok(self, *argv, **options):
        status, out, err = self.ticket(*argv, **options)
        self.assertEqual((status, err), (0, ""), argv)
        return out

    def new(self, title="a title", severity="Medium", **options):
        return self.ok("new", "--title", title, "--module", "mm", "--severity", severity, **options)

    def stored(self, number=1):
        path = f"T/{number:04d}.md"
        return model.parse(store.Store(self.repo).read()[path], path)


class Command(CommandLine):
    def test_new_numbers_tickets_and_writes_the_board(self):
        self.assertIn("T-0001", self.new("first | one", "High"))
        self.assertIn("T-0002", self.new("second", cwd=self.other))
        files = store.Store(self.repo).read()
        self.assertEqual(sorted(files), ["BOARD.md", "NEXT", "T/0001.md", "T/0002.md"])
        self.assertIn("| T-0001 | High | open | 2026-12-28 | - | mm | first \\| one |", files["BOARD.md"])
        self.assertIn("| T-0002 |", files["BOARD.md"])

    def test_claim_records_the_worktree_and_branch_it_runs_in(self):
        self.new()
        with mock.patch.dict(os.environ, {"HOME": str(self.base)}):
            self.ok("claim", "T-0001", cwd=self.other)
        ticket = self.stored()
        self.assertEqual((ticket.owner, ticket.worktree, ticket.branch), (ME, "~/other", "side"))
        self.assertIn("| T-0001 | Medium | claimed |", store.Store(self.repo).read()["BOARD.md"])

    def test_a_detached_head_cannot_claim(self):
        self.new()
        self.git("switch", "-q", "--detach", cwd=self.other)
        status, _, err = self.ticket("claim", "1", cwd=self.other)
        self.assertEqual((status, self.stored().state), (1, "open"))
        self.assertIn("detached", err)

    def test_every_change_but_done_from_the_command_line(self):
        self.new()
        for argv, state in ((("claim", "T-0001"), "claimed"), (("note", "T-0001", "seen it"), "claimed"),
                            (("release", "T-0001"), "open"), (("claim", "T-0001"), "claimed"),
                            (("block", "T-0001", "which way?"), "blocked"),
                            (("unblock", "T-0001", "left"), "open"),
                            (("due", "T-0001", "2027-03-01", "--reason", "waits"), "open"),
                            (("wontfix", "T-0001", "--reason", "not a fault"), "wontfix"),
                            (("reopen", "T-0001", "--reason", "it is"), "open")):
            self.ok(*argv)
            self.assertEqual(self.stored().state, state, argv)
        self.assertEqual(len(self.stored().log), 10)

    def test_show_prints_the_record_and_its_marks(self):
        self.new(severity="High")
        self.ok("claim", "T-0001")
        out = self.ok("show", "T-0001", now=START + 5 * DAY)
        self.assertIn("id: T-0001\n", out)
        self.assertIn("overdue", out)
        self.assertIn("lapsed: no progress for 48 hours", out)

    def test_detail_is_read_from_a_file(self):
        (self.base / "detail.md").write_text("Symptom: it breaks.\n\n## Log\n\nquoted\n")
        self.ok("new", "--title", "t", "--module", "mm", "--severity", "Low",
                "--detail", str(self.base / "detail.md"))
        self.assertEqual(self.stored().detail, "Symptom: it breaks.\n\n## Log\n\nquoted")

    def test_list_puts_overdue_first_and_blocked_apart(self):
        self.new("later", "Low")
        self.new("urgent", "High")
        self.new("asks", "Medium")
        self.new("gone", "Medium")
        self.new("very late", "Low")
        self.ok("claim", "3")
        self.ok("block", "3", "which way?")
        self.ok("wontfix", "4", "--reason", "no")
        self.ok("due", "5", "2026-12-24", "--reason", "promised")
        out = self.ok("list")
        lines = out.splitlines()
        self.assertEqual([line.split()[0] for line in lines if line.startswith("T-")],
                         ["T-0005", "T-0002", "T-0001", "T-0003"])
        self.assertIn("overdue", lines[0])
        self.assertLess(out.index("waiting on you"), out.index("T-0003"))
        self.assertIn("which way?", out)
        self.assertNotIn("T-0004", out)
        self.assertIn("T-0004", self.ok("list", "--all"))

    def test_outside_a_repository_is_an_error_not_an_empty_list(self):
        status, out, err = self.ticket("list", cwd=self.base)
        self.assertEqual((status, out), (1, ""))
        self.assertIn("not a git repository", err)

    def test_an_empty_list_says_so(self):
        self.assertIn("no open tickets", self.ok("list"))

    def test_an_agent_must_be_named_to_change_anything(self):
        status, _, err = self.ticket("new", "--title", "t", "--module", "m", "--severity", "Low", agent="")
        self.assertEqual(status, 1)
        self.assertIn("OURS_AGENT", err)
        self.assertIn("no open tickets", self.ok("list", agent=""))

    def test_a_ticket_that_is_not_there_is_refused(self):
        for argv in (("show", "T-0009"), ("claim", "T-0009"), ("claim", "nine")):
            status, _, err = self.ticket(*argv)
            self.assertEqual(status, 1, argv)
            self.assertIn("ticket", err)

    def test_a_number_is_never_handed_out_again(self):
        self.new()
        store.Store(self.repo).transact(lambda files: ({"NEXT": "1\n"}, "by hand", None))
        status, _, err = self.ticket("new", "--title", "t", "--module", "m", "--severity", "Low")
        self.assertEqual(status, 1)
        self.assertIn("T/0001.md", err)

    def test_two_processes_claim_one_ticket(self):
        self.new()
        cli = Path(__file__).resolve().parents[1] / "cli.py"
        claims = {agent: subprocess.Popen(
            [sys.executable, str(cli), "ticket", "claim", "T-0001", "--agent", agent], cwd=tree,
            env=git_env(), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            for agent, tree in ((ME, self.repo), (OTHER, self.other))}
        results = {agent: (*child.communicate(), child.returncode) for agent, child in claims.items()}
        winner = self.stored().owner
        loser = OTHER if winner == ME else ME
        self.assertEqual((results[winner][2], results[loser][2]), (0, 1), results)
        self.assertIn(f"held by {winner}", results[loser][1])

class Finishing(CommandLine):
    """`done` names a commit; `list` says whether the fix has reached the baseline."""

    def setUp(self):
        super().setUp()
        self.git("branch", "baseline/20260101")
        self.git("branch", "baseline/20261201")
        self.new()
        self.ok("claim", "T-0001", cwd=self.other)

    def commit(self, message, when=START, tree=None):
        env = {"GIT_AUTHOR_DATE": when.isoformat(), "GIT_COMMITTER_DATE": when.isoformat()}
        self.git("commit", "-q", "--allow-empty", "-m", message, cwd=tree or self.other, env=env)
        return self.git("rev-parse", "HEAD", cwd=tree or self.other).strip()

    def merge_into_baseline(self, commit):
        self.git("branch", "-f", "baseline/20261201", commit)

    def test_done_takes_a_commit_that_names_the_ticket(self):
        for message in ("fix it", "fix it\n\nTicket: T-00010", "fix it\n\nsee Ticket: T-0001"):
            with self.subTest(message=message):
                status, _, err = self.ticket("done", "T-0001", "--commit", self.commit(message))
                self.assertEqual(status, 1)
                self.assertIn("Ticket: T-0001", err)
        status, _, err = self.ticket("done", "T-0001", "--commit", "nothing")
        self.assertEqual(status, 1)
        self.assertIn("no commit", err)
        fix = self.commit("fix it\n\nTicket: T-0001")
        self.ok("done", "T-0001", "--commit", fix[:8])
        self.assertEqual((self.stored().state, self.stored().commit), ("done", fix))

    def test_list_shows_a_fix_until_the_baseline_has_it(self):
        fix = self.commit("fix it\n\nTicket: T-0001")
        self.ok("done", "T-0001", "--commit", fix)
        out = self.ok("list")
        self.assertIn("not in baseline/20261201:", out)
        self.assertIn("T-0001", out)
        self.merge_into_baseline(fix)
        self.assertNotIn("T-0001", self.ok("list"))
        self.assertIn("in baseline/20261201", self.ok("list", "--all"))

    def test_a_cherry_picked_fix_counts(self):
        fix = self.commit("fix it\n\nTicket: T-0001")
        self.ok("done", "T-0001", "--commit", fix)
        self.git("switch", "-q", "baseline/20261201", cwd=self.other)
        self.commit("unrelated")
        self.git("cherry-pick", "--allow-empty", fix, cwd=self.other)
        self.assertNotIn("T-0001", self.ok("list"))

    def test_without_a_baseline_nothing_is_said_to_be_missing(self):
        self.git("branch", "-D", "baseline/20260101", "baseline/20261201")
        self.ok("done", "T-0001", "--commit", self.commit("fix it\n\nTicket: T-0001"))
        self.assertIn("no open tickets", self.ok("list"))

    def test_the_fix_from_before_a_reopen_does_not_count_again(self):
        first = self.commit("fix it\n\nTicket: T-0001", when=START)
        self.ok("done", "T-0001", "--commit", first)
        self.merge_into_baseline(first)
        self.ok("reopen", "T-0001", "--reason", "back", now=START + DAY)
        self.ok("claim", "T-0001", cwd=self.other, now=START + DAY)
        status, _, err = self.ticket("done", "T-0001", "--commit", first, now=START + DAY)
        self.assertEqual(status, 1)
        self.assertIn("reopened", err)

        self.git("switch", "-q", "-c", "second", cwd=self.other)
        second = self.commit("fix it again\n\nTicket: T-0001", when=START + 2 * DAY)
        self.ok("done", "T-0001", "--commit", second, now=START + 2 * DAY)
        self.assertIn("not in baseline/20261201:", self.ok("list", now=START + 2 * DAY))
        self.merge_into_baseline(second)
        self.assertNotIn("T-0001", self.ok("list", now=START + 2 * DAY))

REPAIRS = """\
# mm outstanding repairs

## 1. The first thing is wrong

**Severity**
High, it loses data.

**Symptom**
Broken.

```text
## 9. not an item
```

---

## 10. Second: a thing

**严重程度**：中。原因如下。

## 10. Third thing, same number

**Symptom**
No severity.

## A thing without a number

**Severity**
Low.
"""


class Import(CommandLine):
    """`new --from` turns an item of docs/repairs/ into a ticket."""

    FILE = "docs/repairs/261107/mm.md"

    def setUp(self):
        super().setUp()
        (self.repo / self.FILE).parent.mkdir(parents=True)
        (self.repo / self.FILE).write_text(REPAIRS)

    def take(self, key, *more, **options):
        return self.ticket("new", "--from", f"{self.FILE}#{key}", *more, **options)

    def test_an_item_becomes_a_ticket(self):
        self.assertEqual(self.take("1")[0], 0)
        ticket = self.stored()
        self.assertEqual((ticket.title, ticket.module, ticket.severity, ticket.source),
                         ("The first thing is wrong", "mm", "High",
                          f"{self.FILE}#1. The first thing is wrong"))
        self.assertTrue(ticket.detail.startswith("**Severity**"))
        self.assertIn("## 9. not an item", ticket.detail)
        self.assertTrue(ticket.detail.endswith("```"), ticket.detail)
        self.assertEqual((self.repo / self.FILE).read_text(), REPAIRS)

    def test_one_item_gets_one_ticket(self):
        self.take("1")
        (self.repo / self.FILE).write_text(REPAIRS.replace("## 1. The", "## 3. The"))
        for key in ("3", "The first"):
            status, _, err = self.take(key)
            self.assertEqual(status, 1, key)
            self.assertIn("T-0001", err)

    def test_a_number_used_twice_asks_for_the_title(self):
        status, _, err = self.take("10")
        self.assertEqual(status, 1)
        self.assertIn("Second: a thing", err)
        self.assertIn("Third thing", err)
        self.assertEqual(self.take("Second")[0], 0)
        self.assertEqual(self.stored().severity, "Medium")

    def test_an_item_with_no_severity_needs_one(self):
        status, _, err = self.take("Third")
        self.assertEqual(status, 1)
        self.assertIn("--severity", err)
        self.assertEqual(self.take("Third", "--severity", "Low")[0], 0)

    def test_an_item_with_no_number_is_named_by_its_title(self):
        self.assertEqual(self.take("A thing", "--module", "x86")[0], 0)
        self.assertEqual((self.stored().title, self.stored().module),
                         ("A thing without a number", "x86"))

    def test_the_path_is_the_repositorys_wherever_the_command_runs(self):
        below = self.repo / "docs"
        self.assertEqual(self.take("1", cwd=below)[0], 0)
        self.assertEqual(self.stored().source.partition("#")[0], self.FILE)

    def test_what_is_not_an_item_is_refused(self):
        (self.repo / "docs/other.md").write_text(REPAIRS)
        for source in (f"{self.FILE}#7", f"{self.FILE}#T", self.FILE, "docs/other.md#1",
                       "docs/repairs/none.md#1"):
            status, _, err = self.ticket("new", "--from", source)
            self.assertEqual(status, 1, source)
            self.assertTrue(err.startswith("ticket: "), err)
        self.assertIn("no open tickets", self.ok("list"))

    def test_without_from_a_title_module_and_severity_are_needed(self):
        status, _, err = self.ticket("new", "--title", "t")
        self.assertEqual(status, 1)
        self.assertIn("--module", err)
        self.assertIn("--severity", err)

    def test_two_processes_take_one_item(self):
        cli = Path(__file__).resolve().parents[1] / "cli.py"
        children = [subprocess.Popen(
            [sys.executable, str(cli), "ticket", "new", "--from", f"{self.FILE}#1", "--agent", agent],
            cwd=self.repo, env=git_env(), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            for agent in (ME, OTHER)]
        results = [(*child.communicate(), child.returncode) for child in children]
        self.assertEqual(sorted(result[2] for result in results), [0, 1], results)
        self.assertEqual(sorted(store.Store(self.repo).read()), ["BOARD.md", "NEXT", "T/0001.md"])

if __name__ == "__main__":
    unittest.main()
