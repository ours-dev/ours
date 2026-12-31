#!/usr/bin/env python3
"""`./ours ticket landed` and the git hooks that run it. Every repository here
is a temporary one: the real tickets branch is shared by all worktrees."""
from __future__ import annotations

import contextlib
import io
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from datetime import datetime, timedelta
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.common.gitdiff import git_env  # noqa: E402
from ours.ticket import landed, model, run as tickets, store  # noqa: E402

REPO = Path(__file__).resolve().parents[3]
ME = "agents/claude/me"
START = datetime.fromisoformat("2026-12-25T14:00:00+08:00")
HOUR = timedelta(hours=1)
BASE = "baseline/20261201"
# What a worktree needs for its hooks to close tickets.
TOOL = ("ours", ".githooks/post-commit", ".githooks/post-merge", "tools/ours/__init__.py", "tools/ours/cli.py",
        "tools/ours/common", "tools/ours/ticket")


class Repository(unittest.TestCase):
    """On the newest of two baselines, with a branch `work` in a worktree beside it."""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name).resolve()
        self.repo, self.work = self.base / "repo", self.base / "work"
        self.git("init", "-q", "-b", BASE, str(self.repo), cwd=self.base)
        for key, value in (("user.name", "t"), ("user.email", "t@example.invalid"),
                           ("commit.gpgsign", "false"), ("gc.auto", "0")):
            self.git("config", key, value)
        self.populate()
        self.git("add", "-A")
        self.git("commit", "-q", "--allow-empty", "-m", "start")
        self.git("branch", "baseline/20260101")
        self.git("worktree", "add", "-q", "-b", "work", str(self.work))
        self.tree = store.Store(self.repo)

    def populate(self) -> None:
        """Files of the first commit."""

    def run_git(self, *args, cwd=None, **env) -> subprocess.CompletedProcess:
        return subprocess.run(["git", *args], cwd=cwd or self.repo, text=True, capture_output=True,
                              env={**git_env(), "GIT_EDITOR": "true", **env})

    def git(self, *args, cwd=None, **env) -> str:
        done = self.run_git(*args, cwd=cwd, **env)
        self.assertEqual(done.returncode, 0, (args, done.stderr))
        return done.stdout.strip()

    def commit(self, message, cwd=None, when=START + 2 * HOUR) -> str:
        self.git("commit", "-q", "--allow-empty", "-m", message, cwd=cwd, GIT_AUTHOR_DATE=when.isoformat())
        return self.git("rev-parse", "HEAD", cwd=cwd)

    def ticket(self, *steps) -> str:
        """Opens a ticket and takes it through |steps|; returns its name."""
        def change(files):
            updates, message, ticket = tickets.opening(files, "a title", "mm", "Low", "d", None, ME, START)
            for step in steps:
                ticket = step(ticket)
            return {**updates, **tickets.written({**files, **updates}, ticket)}, message, ticket.name
        return self.tree.transact(change)

    def stored(self, name="T-0001") -> model.Ticket:
        return tickets.load(self.tree.read(), tickets.ticket_number(name))

    def tip(self) -> str:
        return self.git("rev-parse", "tickets")


def claim(ticket):
    return model.claim(ticket, ME, START, worktree="~/w", branch="fix/x")


def block(ticket):
    return model.block(ticket, ME, START, "which way?")


def done(ticket):
    return model.done(ticket, ME, START, "abc123")


def wontfix(ticket):
    return model.wontfix(ticket, ME, START, "not a fault")


def reopen(ticket):
    return model.reopen(ticket, ME, START + 5 * HOUR, "back")


class Landed(Repository):
    def landed(self, *argv, cwd=None):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = landed.main(list(argv), now=START + 9 * HOUR, cwd=cwd or self.repo)
        self.assertEqual((status, err.getvalue()), (0, ""))
        return out.getvalue()

    def test_a_claimed_ticket_whose_fix_is_on_the_baseline_is_closed(self):
        self.ticket(claim)
        fix = self.commit("fix\n\nTicket: T-0001")
        self.assertIn("T-0001 done", self.landed(cwd=self.work))
        ticket = self.stored()
        self.assertEqual((ticket.state, ticket.commit, ticket.closed), ("done", fix, START + 9 * HOUR))
        self.assertEqual((ticket.owner, ticket.worktree, ticket.branch, ticket.claimed),
                         (ME, "~/w", "fix/x", START))
        self.assertEqual((ticket.log[-1].agent, ticket.log[-1].action), (landed.AGENT, "done"))
        self.assertIn(fix, ticket.log[-1].note)
        self.assertIn(BASE, ticket.log[-1].note)
        self.assertIn("| T-0001 | Low | done |", self.tree.read()["BOARD.md"])

    def test_running_it_again_changes_nothing(self):
        self.ticket(claim)
        self.commit("fix\n\nTicket: T-0001")
        self.landed()
        before = self.tip()
        self.assertEqual(self.landed(), "landed: nothing to close\n")
        self.assertEqual(self.tip(), before)

    def test_one_commit_closes_each_ticket_it_names(self):
        for _ in range(2):
            self.ticket(claim)
        self.commit("fix\n\nTicket: T-0001\nTicket: T-0002")
        self.landed()
        self.assertEqual([self.stored(n).state for n in ("T-0001", "T-0002")], ["done", "done"])

    def test_a_ticket_in_another_state_is_left_alone_and_an_open_one_is_named(self):
        for steps in ((), (claim, block), (claim, done), (wontfix,)):
            self.ticket(*steps)
        self.commit("fix\n\nTicket: T-0001\nTicket: T-0002\nTicket: T-0003\nTicket: T-0004")
        before = self.tip()
        out = self.landed()
        self.assertEqual(self.tip(), before)
        self.assertIn("T-0001 is open", out)
        for name in ("T-0002", "T-0003", "T-0004"):
            self.assertNotIn(name, out)

    def test_a_commit_elsewhere_does_not_count(self):
        self.ticket(claim)
        self.commit("fix\n\nTicket: T-0001", cwd=self.work)
        self.git("branch", "-f", "baseline/20260101", "work")
        self.landed()
        self.assertEqual(self.stored().state, "claimed")

    def test_the_fix_from_before_a_reopen_does_not_count(self):
        self.ticket(claim, done, reopen, claim)
        self.commit("fix\n\nTicket: T-0001", when=START + 4 * HOUR)
        self.landed()
        self.assertEqual(self.stored().state, "claimed")
        second = self.commit("fix again\n\nTicket: T-0001", when=START + 6 * HOUR)
        self.landed()
        self.assertEqual((self.stored().state, self.stored().commit), ("done", second))

    def test_a_fix_written_in_utc_counts(self):
        self.ticket(claim)
        self.git("commit", "-q", "--allow-empty", "-m", "fix\n\nTicket: T-0001",
                 GIT_AUTHOR_DATE="2026-12-26T00:00:00+0000")
        self.landed()
        self.assertEqual(self.stored().state, "done")

    def test_a_dry_run_says_it_and_writes_nothing(self):
        self.ticket(claim)
        self.commit("fix\n\nTicket: T-0001")
        before = self.tip()
        self.assertIn("T-0001 would be done", self.landed("--dry-run"))
        self.assertEqual(self.tip(), before)

    def test_a_ticket_released_meanwhile_is_not_closed(self):
        self.ticket(claim)
        self.commit("fix\n\nTicket: T-0001")
        base, fixes = tickets.baseline_fixes(self.repo)
        seen = self.stored()

        def release(files):
            after = model.release(tickets.load(files, 1), ME, START)
            return tickets.written(files, after), "released", None
        self.tree.transact(release)
        self.assertIsNone(landed.close(self.tree, seen, fixes, base, START + 9 * HOUR))
        self.assertEqual(self.stored().state, "open")

    def test_without_a_baseline_or_tickets_there_is_nothing_to_close(self):
        self.assertEqual(self.landed(), "landed: nothing to close\n")
        self.git("switch", "-q", "--detach")
        self.git("branch", "-D", BASE, "baseline/20260101")
        self.assertEqual(self.landed(), "landed: nothing to close\n")
        self.assertEqual(self.landed("--hook"), "")


class Hooks(Repository):
    """Real git running the real hooks."""

    def populate(self) -> None:
        for name in TOOL:
            target = self.repo / name
            target.parent.mkdir(parents=True, exist_ok=True)
            if (REPO / name).is_dir():
                shutil.copytree(REPO / name, target, ignore=shutil.ignore_patterns("__pycache__"))
            else:
                shutil.copy2(REPO / name, target)
        (self.repo / ".gitignore").write_text("__pycache__/\n")

    def setUp(self):
        super().setUp()
        self.git("config", "core.hooksPath", ".githooks")
        self.ticket(claim)

    def write(self, text, cwd, message) -> None:
        (cwd / "file").write_text(text)
        self.git("add", "file", cwd=cwd)
        self.commit(message, cwd=cwd)

    def state(self) -> str:
        return self.stored().state

    def test_a_direct_commit_on_the_baseline(self):
        done = self.run_git("commit", "--allow-empty", "-m", "fix\n\nTicket: T-0001")
        self.assertEqual((done.returncode, self.state()), (0, "done"), done.stderr)
        self.assertIn("T-0001 done", done.stderr)

    def test_a_fast_forward(self):
        self.commit("fix\n\nTicket: T-0001", cwd=self.work)
        self.assertEqual(self.state(), "claimed")
        self.git("merge", "-q", "--ff-only", "work")
        self.assertEqual(self.state(), "done")

    def test_a_merge_commit(self):
        self.commit("fix\n\nTicket: T-0001", cwd=self.work)
        self.git("merge", "-q", "--no-ff", "-m", "merge", "work")
        self.assertEqual(self.state(), "done")

    def test_a_merge_finished_after_conflicts(self):
        for finish in (("commit", "--no-edit"), ("merge", "--continue")):
            with self.subTest(finish=finish):
                name = self.ticket(claim)
                self.git("reset", "-q", "--hard", BASE, cwd=self.work)
                self.write(f"theirs {name}", self.work, f"fix\n\nTicket: {name}")
                self.write(f"ours {name}", self.repo, "other work")
                self.assertNotEqual(self.run_git("merge", "work").returncode, 0)
                self.assertEqual(self.stored(name).state, "claimed")
                (self.repo / "file").write_text(f"both {name}")
                self.git("add", "file")
                self.git(*finish)
                self.assertEqual(self.stored(name).state, "done")

    def test_a_pull(self):
        clone = self.base / "clone"
        self.git("clone", "-q", str(self.repo), str(clone), cwd=self.base)
        self.commit("fix\n\nTicket: T-0001", cwd=self.work)
        self.git("push", "-q", str(clone), "work:refs/heads/incoming", cwd=self.work)
        self.git("pull", "-q", "--ff-only", str(clone), "incoming")
        self.assertEqual(self.state(), "done")

    def test_a_ref_moved_without_a_hook_is_caught_by_the_next_commit(self):
        self.commit("fix\n\nTicket: T-0001", cwd=self.work)
        self.git("update-ref", f"refs/heads/{BASE}", "work")
        self.assertEqual(self.state(), "claimed")
        self.commit("unrelated")
        self.assertEqual(self.state(), "done")

    def test_a_commit_or_merge_on_another_branch_closes_nothing(self):
        self.commit("fix\n\nTicket: T-0001", cwd=self.work)
        self.git("switch", "-q", "-c", "third")
        self.git("merge", "-q", "--no-ff", "-m", "merge", "work")
        self.assertEqual(self.state(), "claimed")

    def test_the_ticket_commit_is_not_the_fixs_authors(self):
        """git hands the hook the author and the date of the commit just made."""
        self.git("commit", "-q", "--allow-empty", "-m", "fix\n\nTicket: T-0001",
                 "--author", "Other <o@example.invalid>", "--date", "2020-01-01T00:00:00+0000")
        self.assertEqual(self.state(), "done")
        author = self.git("log", "-1", "--format=%an %ad", "--date=format:%Y", "tickets")
        self.assertEqual(author, f"t {datetime.now().year}")

    def test_from_a_linked_worktree_and_with_no_word_when_nothing_landed(self):
        self.git("switch", "-q", "--detach")
        self.git("switch", "-q", BASE, cwd=self.work)
        quiet = self.run_git("commit", "-q", "--allow-empty", "-m", "unrelated", cwd=self.work)
        self.assertEqual((quiet.returncode, quiet.stderr), (0, ""))
        self.commit("fix\n\nTicket: T-0001", cwd=self.work)
        self.assertEqual(self.state(), "done")

    def test_an_error_is_printed_and_the_commit_stands(self):
        (self.repo / ".git/refs/heads/tickets.lock").write_text("")
        started = time.monotonic()
        done = self.run_git("commit", "--allow-empty", "-m", "fix\n\nTicket: T-0001")
        self.assertEqual((done.returncode, self.state()), (0, "claimed"))
        self.assertIn("tickets.lock", done.stderr)
        self.assertLess(time.monotonic() - started, 15)
        (self.repo / "tools/ours/ticket/landed.py").write_text("raise RuntimeError('broken')\n")
        self.commit("more", cwd=self.work)
        done = self.run_git("merge", "--no-ff", "-m", "merge", "work")
        self.assertEqual(done.returncode, 0)
        self.assertIn("RuntimeError: broken", done.stderr)

    def test_a_worktree_without_the_command_commits_and_merges_in_silence(self):
        shutil.rmtree(self.repo / "tools")
        self.commit("work", cwd=self.work)
        for args in (("commit", "-q", "--allow-empty", "-m", "fix\n\nTicket: T-0001"),
                     ("merge", "-q", "--no-ff", "-m", "merge", "work")):
            done = self.run_git(*args)
            self.assertEqual((done.returncode, done.stderr), (0, ""), args)
        self.assertEqual(self.state(), "claimed")


if __name__ == "__main__":
    unittest.main()
