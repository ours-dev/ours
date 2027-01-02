#!/usr/bin/env python3
"""Tests of `./ours ticket sync` (.agents/tasks/ticket-github-sync/DESIGN.md)."""
from __future__ import annotations

import contextlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.common.gitdiff import git_env  # noqa: E402
from ours.ticket import model, run as tickets, store, sync  # noqa: E402

ZONE = timezone(timedelta(hours=8))
NOW = datetime(2027, 1, 1, 12, 0, tzinfo=ZONE)
AGENT = "agents/claude/test"


class FakeGh:
    """In-memory GitHub Issues & Labels API backing `sync.main(..., ask=fake)`."""

    def __init__(self) -> None:
        self.next_number = 1
        self.issues: dict[int, dict] = {}
        self.labels: set[str] = set()
        self.calls: list[tuple[str, ...]] = []
        self.comments: dict[int, list[str]] = {}

    def add_issue(
        self,
        title: str,
        body: str = "",
        labels: tuple[str, ...] = (),
        state: str = "OPEN",
        state_reason: str = "",
    ) -> int:
        number = self.next_number
        self.next_number += 1
        self.issues[number] = {
            "number": number,
            "state": state,
            "stateReason": state_reason,
            "title": title,
            "body": body,
            "labels": [{"name": lbl} for lbl in labels],
            "url": f"https://github.com/ours-dev/ours/issues/{number}",
        }
        self.labels.update(labels)
        return number

    def __call__(self, *args: str) -> str:
        self.calls.append(args)
        if args[:2] == ("issue", "list"):
            return json.dumps(list(self.issues.values()))
        if args[:2] == ("label", "list"):
            return json.dumps([{"name": name} for name in sorted(self.labels)])
        if args[:2] == ("label", "create"):
            self.labels.add(args[2])
            return ""
        if args[:2] == ("issue", "create"):
            title, body, labels = "", "", []
            i = 2
            while i < len(args):
                if args[i] == "--title":
                    title = args[i + 1]
                    i += 2
                elif args[i] == "--body":
                    body = args[i + 1]
                    i += 2
                elif args[i] == "--label":
                    labels.append(args[i + 1])
                    i += 2
                else:
                    i += 1
            number = self.add_issue(title, body, tuple(labels))
            return self.issues[number]["url"] + "\n"
        if args[:2] == ("issue", "edit"):
            number = int(args[2])
            issue = self.issues[number]
            labels = [lbl["name"] for lbl in issue["labels"]]
            i = 3
            while i < len(args):
                if args[i] == "--title":
                    issue["title"] = args[i + 1]
                    i += 2
                elif args[i] == "--body":
                    issue["body"] = args[i + 1]
                    i += 2
                elif args[i] == "--add-label":
                    if args[i + 1] not in labels:
                        labels.append(args[i + 1])
                    i += 2
                elif args[i] == "--remove-label":
                    labels = [lbl for lbl in labels if lbl != args[i + 1]]
                    i += 2
                else:
                    i += 1
            issue["labels"] = [{"name": lbl} for lbl in labels]
            return ""
        if args[:2] == ("issue", "close"):
            number = int(args[2])
            issue = self.issues[number]
            issue["state"] = "CLOSED"
            if "--reason" in args:
                reason = args[args.index("--reason") + 1]
                issue["stateReason"] = "NOT_PLANNED" if reason == "not planned" else "COMPLETED"
            if "--comment" in args:
                self.comments.setdefault(number, []).append(args[args.index("--comment") + 1])
            return ""
        if args[:2] == ("issue", "reopen"):
            number = int(args[2])
            self.issues[number]["state"] = "OPEN"
            self.issues[number]["stateReason"] = "REOPENED"
            return ""
        raise AssertionError(f"unexpected gh call: {args}")

    def write_calls(self) -> list[tuple[str, ...]]:
        return [c for c in self.calls if c[:2] not in (("issue", "list"), ("label", "list"))]


class ModelGithubField(unittest.TestCase):
    def test_optional_github_field_round_trips_and_preserves_legacy(self):
        base = model.open_ticket(1, "bug", "kernel/mm", "High", "detail", None, AGENT, NOW)
        rendered_unlinked = model.render(base)
        self.assertNotIn("github:", rendered_unlinked)
        self.assertEqual(model.parse(rendered_unlinked, "T/0001.md"), base)

        linked = model.link_github(base, sync.AGENT, NOW, 42)
        rendered_linked = model.render(linked)
        self.assertIn("github: #42\n", rendered_linked)
        self.assertEqual(model.parse(rendered_linked, "T/0001.md"), linked)
        # Re-linking the same issue is a no-op; a different issue is refused.
        self.assertEqual(model.link_github(linked, sync.AGENT, NOW, 42), linked)
        with self.assertRaises(model.Refused):
            model.link_github(linked, sync.AGENT, NOW, 99)


class TicketSync(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.base = Path(scratch.name).resolve()
        self.origin = self.base / "origin.git"
        self.repo = self.base / "repo"
        self.peer = self.base / "peer"
        self.git(["init", "-q", "--bare", str(self.origin)], cwd=self.base)
        self.git(["clone", "-q", str(self.origin), str(self.repo)], cwd=self.base)
        for name, value in (("user.name", "t"), ("user.email", "t@t"), ("commit.gpgsign", "false")):
            self.git(["config", name, value], cwd=self.repo)
        (self.repo / "a.txt").write_text("hi\n")
        self.git(["add", "a.txt"], cwd=self.repo)
        self.git(["commit", "-q", "-m", "init"], cwd=self.repo)
        self.git(["push", "-q", "-u", "origin", "HEAD"], cwd=self.repo)
        self.tree = store.Store(self.repo)
        self.gh = FakeGh()

    def git(self, args: list[str], cwd: Path) -> str:
        done = subprocess.run(["git", *args], cwd=cwd, env=git_env(), capture_output=True, text=True)
        if done.returncode != 0:
            raise AssertionError(f"git {args}: {done.stderr}")
        return done.stdout.strip()

    def open_local(self, title: str, module: str = "kernel/mm", severity: str = "High",
                   detail: str = "Symptom: crash") -> model.Ticket:
        return self.tree.transact(
            lambda files: tickets.opening(files, title, module, severity, detail, None, AGENT, NOW)
        )

    def run_sync(self, *argv: str, cwd: Path | None = None) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            status = sync.main(list(argv), ask=self.gh, now=NOW, cwd=cwd or self.repo)
        return status, out.getvalue()

    def test_mirrors_active_tickets_skips_historical_closed_and_is_idempotent(self):
        active = self.open_local("PMM leak", "kernel/mm", "High")
        closed = self.open_local("Old fixed bug", "tools/ours", "Low")
        self.tree.transact(lambda files: (
            tickets.written(files, model.wontfix(tickets.load(files, closed.number), AGENT, NOW, "old")),
            "wontfix\n",
            None,
        ))

        status, out = self.run_sync()
        self.assertEqual(status, 0, out)
        self.assertEqual(len(self.gh.issues), 1)
        issue = self.gh.issues[1]
        self.assertEqual(issue["title"], "[T-0001] PMM leak")
        self.assertIn("<!-- ours-ticket: T-0001 -->", issue["body"])
        self.assertEqual({lbl["name"] for lbl in issue["labels"]},
                         {"ticket", "state:open", "severity:High", "module:kernel"})

        # Local ticket recorded github: #1, and historical closed ticket stayed unlinked.
        reloaded = tickets.load(self.tree.read(), active.number)
        self.assertEqual(reloaded.github, 1)
        self.assertIsNone(tickets.load(self.tree.read(), closed.number).github)

        # Second sync is strictly idempotent (zero GitHub writes).
        self.gh.calls.clear()
        status2, out2 = self.run_sync()
        self.assertEqual(status2, 0, out2)
        self.assertEqual(self.gh.write_calls(), [])
        self.assertIn("already up to date", out2)

    def test_import_new_github_issue_preserves_human_body_and_custom_labels(self):
        num = self.gh.add_issue(
            "Panic on boot with NVMe",
            body="Found on my ThinkPad.\n\nSteps to reproduce...",
            labels=("bug", "severity:High", "module:driver"),
        )
        status, out = self.run_sync()
        self.assertEqual(status, 0, out)
        self.assertIn(f"imported GitHub #{num} -> T-0001", out)

        imported = tickets.load(self.tree.read(), 1)
        self.assertEqual((imported.severity, imported.module, imported.github), ("High", "driver", num))
        self.assertEqual(imported.source, f"github:#{num}")

        # Human body and custom 'bug' label are preserved while managed status block is appended.
        issue = self.gh.issues[num]
        self.assertIn("Found on my ThinkPad.", issue["body"])
        self.assertIn("<!-- ours-ticket: T-0001 -->", issue["body"])
        self.assertIn("bug", {lbl["name"] for lbl in issue["labels"]})
        self.assertIn("state:open", {lbl["name"] for lbl in issue["labels"]})

        # Second run does not re-import or rewrite.
        self.gh.calls.clear()
        self.assertEqual(self.run_sync()[0], 0)
        self.assertEqual(len(tickets.tickets(self.tree.read())), 1)
        self.assertEqual(self.gh.write_calls(), [])

    def test_local_lifecycle_updates_and_closes_issue_and_guards_manual_close(self):
        t = self.open_local("Timer drift", "kernel/time", "Medium")
        self.assertEqual(self.run_sync()[0], 0)

        # Claim locally -> GitHub label updates to state:claimed and status block updates.
        self.tree.transact(lambda files: (
            tickets.written(files, model.claim(tickets.load(files, t.number), AGENT, NOW,
                                               worktree="~/wt", branch="fix/T-0001")),
            "claim\n",
            None,
        ))
        self.assertEqual(self.run_sync()[0], 0)
        self.assertIn("state:claimed", {lbl["name"] for lbl in self.gh.issues[1]["labels"]})
        self.assertNotIn("state:open", {lbl["name"] for lbl in self.gh.issues[1]["labels"]})
        self.assertIn("`fix/T-0001`", self.gh.issues[1]["body"])

        # Human closes Issue #1 manually on GitHub while ticket is still claimed locally -> CONFLICT.
        self.gh.issues[1]["state"] = "CLOSED"
        status_conflict, out_conflict = self.run_sync()
        self.assertEqual(status_conflict, 1, out_conflict)
        self.assertIn("CONFLICT T-0001 (#1)", out_conflict)
        self.assertEqual(self.gh.issues[1]["state"], "CLOSED")

        # Explicit --force-reopen resolves by reopening.
        status_reopen, _ = self.run_sync("--force-reopen")
        self.assertEqual(status_reopen, 0)
        self.assertEqual(self.gh.issues[1]["state"], "OPEN")

        # Local done -> GitHub Issue closes as COMPLETED with commit hash comment.
        self.tree.transact(lambda files: (
            tickets.written(files, model.done(tickets.load(files, t.number), AGENT, NOW, "deadbeef1234")),
            "done\n",
            None,
        ))
        self.assertEqual(self.run_sync()[0], 0)
        self.assertEqual(self.gh.issues[1]["state"], "CLOSED")
        self.assertEqual(self.gh.issues[1]["stateReason"], "COMPLETED")
        self.assertTrue(any("deadbeef1234" in c for c in self.gh.comments[1]))

    def test_crash_recovery_relinks_existing_marker_without_duplicate_issue(self):
        self.open_local("Crash recovery test", "kernel/mm", "High")
        # Simulate a prior run that created Issue #1 on GitHub before crashing.
        self.gh.add_issue(
            "[T-0001] Crash recovery test",
            body="Detail\n\n<!-- ours-ticket-status:start -->\n<!-- ours-ticket: T-0001 -->\n<!-- ours-ticket-status:end -->",
            labels=("ticket", "state:open"),
        )
        status, out = self.run_sync()
        self.assertEqual(status, 0, out)
        self.assertIn("linked T-0001 -> existing GitHub #1", out)
        self.assertEqual(len(self.gh.issues), 1)
        self.assertEqual(tickets.load(self.tree.read(), 1).github, 1)

    def test_dry_run_makes_no_writes_to_github_local_or_origin(self):
        self.open_local("Dry run ticket", "kernel/mm", "High")
        self.gh.add_issue("Web issue", body="From phone")
        before_tip = self.git(["rev-parse", store.BRANCH], cwd=self.repo)
        status, out = self.run_sync("--dry-run")
        self.assertEqual(status, 0, out)
        self.assertIn("would import GitHub #1", out)
        self.assertIn("would create GitHub Issue for T-0001", out)
        self.assertEqual(self.gh.write_calls(), [])
        self.assertEqual(self.git(["rev-parse", store.BRANCH], cwd=self.repo), before_tip)
        self.assertEqual(self.git(["ls-remote", str(self.origin), store.BRANCH], cwd=self.repo), "")

    def test_multi_machine_tickets_branch_fast_forward_and_divergence_guard(self):
        self.open_local("From machine A", "kernel/mm", "High")
        self.assertEqual(self.run_sync("--no-github")[0], 0)

        # Clone a second machine and pull tickets via `ours ticket sync --no-github`.
        self.git(["clone", "-q", str(self.origin), str(self.peer)], cwd=self.base)
        for name, value in (("user.name", "p"), ("user.email", "p@p"), ("commit.gpgsign", "false")):
            self.git(["config", name, value], cwd=self.peer)
        status, out = self.run_sync("--no-github", cwd=self.peer)
        self.assertEqual(status, 0, out)
        self.assertIn("fast-forwarded", out)
        self.assertEqual(tickets.load(store.Store(self.peer).read(), 1).title, "From machine A")

        # Diverge both machines offline -> sync refuses to overwrite either side.
        self.open_local("Machine A offline", "kernel/mm", "Low")
        self.assertEqual(self.run_sync("--no-github")[0], 0)
        store.Store(self.peer).transact(
            lambda files: tickets.opening(files, "Machine B offline", "kernel/mm", "Low", "", None, AGENT, NOW)
        )
        status_div, out_div = self.run_sync("--no-github", cwd=self.peer)
        self.assertEqual(status_div, 1, out_div)
        self.assertIn("diverged", out_div)


if __name__ == "__main__":
    unittest.main()
