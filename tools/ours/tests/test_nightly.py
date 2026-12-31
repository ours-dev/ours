#!/usr/bin/env python3
"""`./ours ticket nightly`: a failed nightly run becomes tickets."""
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
from ours.ticket import model, nightly, run as tickets, store  # noqa: E402

NOW = datetime(2026, 12, 31, 12, tzinfo=timezone.utc)
ME = "agents/claude/test"
PROFILES = ("high-mem", "numa")


def log(*lines: str) -> str:
    return "".join(f"extended-boot\tUNKNOWN STEP\t2026-12-31T01:02:38.5800306Z {line}\n" for line in lines)


HIGH_MEM = ("dbg        PASS  shell finished at 6.8s · 51 passed, 5 skipped, 0 failed", "high-mem       PASS")
MIXED = ("    [105455672576 cpu3 error] ktest: FAIL SchedStress.Mixed "
         "../../../kernel/tests/sched_stress.cpp:759: joined is false: every worker ends in time")
NUMA = log(*HIGH_MEM, "ktest      FAIL  315 passed, 1 failed, 4 skipped · 103.1s", MIXED, MIXED,
           "numa           FAIL  exit 1", "##[error]Process completed with exit code 1.")


class Reading(unittest.TestCase):
    def test_a_test_that_fails_twice_is_one_failure(self):
        [found] = nightly.failures(NUMA, PROFILES)
        self.assertEqual((found.key, found.where, found.is_test), ("SchedStress.Mixed", "numa", True))
        self.assertTrue(found.symptom.startswith("kernel/tests/sched_stress.cpp:759: joined is false"))

    def test_a_boot_that_fails_is_its_profiles_failure(self):
        [found] = nightly.failures(log("rel        FAIL  QEMU exited", "high-mem       FAIL  exit 1",
                                       "numa           PASS"), PROFILES)
        self.assertEqual((found.key, found.symptom), ("Nightly high-mem fails", "rel FAIL QEMU exited"))

    def test_tests_the_log_does_not_name_are_not_dropped(self):
        found = nightly.failures(NUMA.replace("1 failed", "12 failed"), PROFILES)
        self.assertEqual([each.key for each in found], ["SchedStress.Mixed", "Nightly numa fails"])

    def test_a_job_that_never_got_to_a_profile_is_the_jobs_failure(self):
        [found] = nightly.failures(log("##[error]Unable to locate package ovmf"), PROFILES)
        self.assertEqual((found.key, found.symptom), ("Nightly job fails", "Unable to locate package ovmf"))


class Recording(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve()
        self.git("init", "-q", "-b", "work")
        self.commit("start")
        self.tree = store.Store(self.root)
        self.runs = {101: NUMA}
        self.status = {}
        self.asked = []

    def git(self, *args: str) -> str:
        return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", *args], cwd=self.root,
                              env={**git_env()}, capture_output=True, text=True, check=True).stdout.strip()

    def commit(self, message: str) -> None:
        self.git("commit", "-q", "--allow-empty", "-m", message)
        # The store commits with the repository's own identity.
        self.git("config", "user.name", "t")
        self.git("config", "user.email", "t@t")

    def ask(self, *args: str) -> str:
        self.asked.append(args[1])
        if args[1] == "view":
            return self.runs[int(args[2])]
        head = self.git("rev-parse", "HEAD")
        return json.dumps([{"databaseId": n, "headSha": head, "createdAt": "2026-12-31T00:43:52Z", "url": f"https://x/{n}",
                            "status": self.status.get(n, "completed"),
                            "conclusion": "failure" if self.runs[n] else "success"} for n in self.runs])

    def nightly(self, *argv: str, now: datetime = NOW, ask=None) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            status = nightly.main(list(argv), ask=ask or self.ask, now=now, cwd=self.root)
        return status, out.getvalue()

    def tickets(self) -> list[model.Ticket]:
        return tickets.tickets(self.tree.read())

    def ticket(self, title: str, *changes, module: str = "kernel/task", detail: str = "d") -> None:
        def change(files):
            updates, message, ticket = tickets.opening(files, title, module, "Low", detail, None, ME, NOW)
            for step in changes:
                ticket = step(ticket)
            return {**updates, **tickets.written({**files, **updates}, ticket)}, message, None
        self.tree.transact(change)

    def test_a_new_failure_opens_a_ticket_once(self):
        self.assertIn("T-0001 opened", self.nightly()[1])
        [ticket] = self.tickets()
        self.assertEqual((ticket.title, ticket.state), ("SchedStress.Mixed fails in the nightly run", "open"))
        self.assertIn("https://x/101", ticket.detail)
        (self.root / ".git" / nightly.STATE).unlink()
        self.assertEqual(self.nightly(), (0, "nightly: nothing new\n"))
        self.assertEqual(self.tickets(), [ticket])

    def test_the_next_night_is_a_line_in_the_same_ticket(self):
        self.nightly()
        self.runs[102] = NUMA
        self.asked.clear()
        self.assertIn("T-0001 failed again", self.nightly()[1])
        self.assertEqual(self.asked, ["list", "view"])  # run 101 is not read again
        [ticket] = self.tickets()
        self.assertEqual((ticket.state, ticket.log[-1].action), ("open", "failed-again"))
        self.assertIn("run 102", ticket.log[-1].note)

    def test_only_a_kernel_ticket_is_found_by_its_text(self):
        self.ticket("The runner drops lines", module="tools/ours", detail="as for SchedStress.Mixed")
        self.assertIn("T-0002 opened", self.nightly()[1])
        self.setUp()
        self.ticket("Four tests fail in CI", detail="Symptom: SchedStress.Mixed, and others.")
        self.assertIn("T-0001 failed again", self.nightly()[1])

    def test_a_longer_test_name_is_another_test(self):
        self.ticket("SchedStress.MixedMore is slow")
        self.nightly()
        self.assertEqual(len(self.tickets()), 2)

    def test_a_done_ticket_reopens_only_when_the_run_had_the_fix(self):
        claim = lambda t: model.claim(t, ME, NOW, worktree="w", branch="b")  # noqa: E731
        self.ticket("SchedStress.Mixed hangs", claim, lambda t: model.done(t, ME, NOW, "abc"))
        self.assertEqual(self.nightly()[1], "nightly: nothing new\n")
        self.commit("fix\n\nTicket: T-0001")
        self.runs[102] = NUMA
        self.assertIn("T-0001 reopened", self.nightly()[1])
        self.assertEqual(self.tickets()[0].state, "open")

    def test_what_the_user_will_not_fix_is_left_alone(self):
        self.ticket("SchedStress.Mixed hangs", lambda t: model.wontfix(t, ME, NOW, "no"))
        self.assertEqual(self.nightly()[1], "nightly: nothing new\n")

    def test_a_run_still_going_is_read_when_it_has_ended(self):
        self.status[101] = "in_progress"
        self.assertEqual(self.nightly()[1], "nightly: nothing new\n")
        self.status.clear()
        self.assertIn("opened", self.nightly()[1])

    def test_a_run_that_could_not_be_read_is_read_the_next_time(self):
        def broken(*args):
            if args[1] == "view":
                raise nightly.NightlyError("offline")
            return self.ask(*args)
        status, said = self.nightly(ask=broken)
        self.assertEqual(status, 1)
        self.assertIn("offline", said)
        self.assertIn("opened", self.nightly()[1])

    def test_a_run_without_a_log_does_not_hold_up_the_ones_after_it(self):
        def no_machine(*args):
            if args[1:3] == ("view", "101"):
                raise nightly.NoLog("it left no log")
            return self.ask(*args)
        self.runs[102] = NUMA
        status, said = self.nightly(ask=no_machine)
        self.assertEqual(status, 0)
        self.assertIn("run 101 left no log", said)
        self.assertIn("run 102 ", self.tickets()[0].detail)
        self.assertEqual(len(self.tickets()), 1)

    def test_a_dry_run_writes_nothing(self):
        self.assertIn("opened", self.nightly("--dry-run")[1])
        self.assertEqual(self.tickets(), [])
        self.assertFalse((self.root / ".git" / nightly.STATE).exists())

    def test_the_hook_asks_once_an_hour_and_speaks_only_of_news(self):
        self.assertIn("T-0001 opened", json.loads(self.nightly("--claude-hook")[1])["systemMessage"])
        self.asked.clear()
        self.assertEqual(self.nightly("--claude-hook", now=NOW + timedelta(minutes=59)), (0, ""))
        self.assertEqual(self.asked, [])
        self.assertEqual(self.nightly("--claude-hook", now=NOW + timedelta(minutes=61)), (0, ""))
        self.assertEqual(self.asked, ["list"])


if __name__ == "__main__":
    unittest.main()
