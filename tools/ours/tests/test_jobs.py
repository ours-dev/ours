#!/usr/bin/env python3
"""Tests of tools/ours/common/jobs.py: what a command says of itself while it
runs, and what is left of it afterwards (.agents/tasks/monitor-tasks/DESIGN.md)."""
from __future__ import annotations

import os
import signal
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

TOOLS = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(TOOLS))
from ours.common import jobs  # noqa: E402


class Base(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        patch = mock.patch.dict(os.environ, {"OURS_GATE_DIR": temporary.name})
        patch.start()
        self.addCleanup(patch.stop)
        for name in ("OURS_GATE", "CI", jobs.VARIABLE):
            os.environ.pop(name, None)

    def only(self) -> dict:
        (job,) = jobs.every()
        return job

    def stages(self) -> list[tuple[str, str]]:
        return [(stage["name"], stage["state"]) for stage in self.only()["stages"]]

    def child(self, code: str) -> subprocess.Popen:
        """A process of its own that runs |code| and is left waiting for its
        input to end once it has printed a line."""
        head = f"import sys; sys.path.insert(0, {str(TOOLS)!r}); from ours.common import jobs\n"
        process = subprocess.Popen([sys.executable, "-c", head + code], stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, text=True)
        self.addCleanup(process.stdout.close)
        self.addCleanup(process.stdin.close)
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)
        return process


class Stages(Base):
    def test_a_plan_is_followed(self):
        with jobs.command("test --smp 1") as job:
            jobs.plan("build", "host-tests", "ktest")
            self.assertEqual(self.stages(), [("build", "pending"), ("host-tests", "pending"),
                                             ("ktest", "pending")])
            with jobs.stage("build"):
                self.assertEqual(self.stages()[0], ("build", "running"))
            with jobs.stage("host-tests") as stage:
                stage.ok, stage.passed, stage.failed = False, 250, 3
            jobs.skip("ktest", "passed-before")
            job.status = 1
        over = self.only()
        self.assertEqual((over["command"], over["state"]), ("test --smp 1", "failed"))
        self.assertEqual([(s["name"], s["state"], s["passed"], s["failed"], s["why"])
                          for s in over["stages"]],
                         [("build", "passed", None, None, None),
                          ("host-tests", "failed", 250, 3, None),
                          ("ktest", "skipped", None, None, "passed-before")])
        self.assertLessEqual(over["started"], over["stages"][0]["began"])
        self.assertLessEqual(over["stages"][1]["ended"], over["ended"])

    def test_two_stages_run_side_by_side(self):
        with jobs.command("test"):
            jobs.plan("boot-dbg", "boot-rel")
            dbg, rel = jobs.begin("boot-dbg"), jobs.begin("boot-rel")
            rel.end(True)
            self.assertEqual(self.stages(), [("boot-dbg", "running"), ("boot-rel", "passed")])
            dbg.end(False, at=12.5)
            self.assertEqual(self.only()["stages"][0]["ended"], 12.5)

    def test_a_plan_made_again_adds_only_what_is_missing(self):
        with jobs.command("commit"):
            jobs.plan("lint", "build", "tidy", "build", "ktest")
            jobs.plan("lint", "build", "tidy")
            self.assertEqual(len(self.stages()), 5)
            for name in ("lint", "build", "tidy"):
                with jobs.stage(name):
                    pass
            jobs.plan("build", "ktest", "debugger")
            self.assertEqual(self.stages()[3:], [("build", "pending"), ("ktest", "pending"),
                                                 ("debugger", "pending")])

    def test_a_stage_nobody_planned_comes_before_those_still_to_run(self):
        with jobs.command("test"):
            jobs.plan("ktest")
            with jobs.stage("build"):
                self.assertEqual(self.stages(), [("build", "running"), ("ktest", "pending")])

    def test_a_round_starts_its_stages_over(self):
        with jobs.command("test --repeat 3"):
            jobs.plan("build", "ktest")
            with jobs.stage("build"):
                pass
            for index in (1, 2):
                jobs.round_of(index, 3, "ktest")
                with jobs.stage("ktest"):
                    self.assertEqual(self.stages(), [("build", "passed"), ("ktest", "running")])
            self.assertEqual(self.only()["round"], [2, 3])

    def test_a_stage_that_raises_failed(self):
        with self.assertRaises(ValueError), jobs.command("build"):
            with jobs.stage("build"):
                raise ValueError
        self.assertEqual(self.stages(), [("build", "failed")])

    def test_words_nobody_can_show_are_refused(self):
        with jobs.command("build"):
            with self.assertRaises(ValueError):
                jobs.plan("biuld")
            with self.assertRaises(ValueError):
                jobs.skip("build", "because")


class Ends(Base):
    def test_what_was_not_reached_says_so(self):
        with jobs.command("test") as job:
            jobs.plan("build", "ktest")
            with jobs.stage("build") as stage:
                stage.ok = False
            job.status = 1
        self.assertEqual(self.stages(), [("build", "failed"), ("ktest", "unreached")])

    def test_a_killed_command_was_cut_short(self):
        child = self.child("with jobs.command('test'):\n"
                           "  jobs.plan('build', 'ktest'); jobs.begin('build')\n"
                           "  print('ready', flush=True); sys.stdin.read()\n")
        self.assertEqual(child.stdout.readline(), "ready\n")
        self.assertEqual((self.only()["state"], self.stages()),
                         ("running", [("build", "running"), ("ktest", "pending")]))
        child.send_signal(signal.SIGKILL)
        child.wait()
        self.assertEqual((self.only()["state"], self.stages()),
                         ("interrupted", [("build", "interrupted"), ("ktest", "unreached")]))
        self.assertIsNone(self.only()["ended"])

    def test_an_interrupt_is_not_a_failure(self):
        with self.assertRaises(KeyboardInterrupt), jobs.command("build"):
            with jobs.stage("build"):
                raise KeyboardInterrupt
        self.assertEqual((self.only()["state"], self.stages()),
                         ("interrupted", [("build", "interrupted")]))

    def test_leaving_by_exit_keeps_the_status(self):
        with self.assertRaises(SystemExit), jobs.command("build"):
            jobs.plan("build")
            sys.exit(2)
        self.assertEqual(self.only()["state"], "failed")

    def test_only_the_newest_that_are_over_are_kept(self):
        with jobs.command("test"):
            jobs.plan("build")
            running = jobs.every()[0]["key"]
            with mock.patch.dict(os.environ):
                del os.environ[jobs.VARIABLE]
                for number in range(jobs.KEPT + 3):
                    done = self.child(f"with jobs.command('build {number}') as job:\n"
                                      "  jobs.plan('build'); job.status = 0\n")
                    done.wait()
            found = jobs.every()
        # The last one made room for itself, and is over too.
        self.assertEqual(len(found), jobs.KEPT + 2)
        self.assertEqual(found[0]["key"], running)
        self.assertEqual(found[-1]["command"], f"build {jobs.KEPT + 2}")


class Whose(Base):
    def test_a_command_run_by_another_is_part_of_its_job(self):
        with jobs.command("commit") as job:
            jobs.plan("lint", "build")
            child = self.child("with jobs.command('check') as job:\n"
                               "  jobs.plan('lint')\n"
                               "  with jobs.stage('lint'): pass\n"
                               "  job.status = 1\n")
            child.wait()
            self.assertEqual(self.only()["command"], "commit")
            self.assertEqual((self.only()["state"], self.stages()),
                             ("running", [("lint", "passed"), ("build", "pending")]))
            self.assertEqual(self.only()["pids"], [os.getpid(), child.pid])
            job.status = 0
        self.assertEqual(self.only()["state"], "passed")
        self.assertNotIn(jobs.VARIABLE, os.environ)

    def test_what_a_sealed_stage_runs_is_not(self):
        """The tools' own tests run commands, which are nobody's job."""
        with jobs.command("commit"):
            with jobs.stage("tool-tests", sealed=True):
                self.assertNotIn(jobs.VARIABLE, os.environ)
            self.assertIn(jobs.VARIABLE, os.environ)
        self.assertEqual(self.stages(), [("tool-tests", "passed")])

    def test_a_command_without_stages_leaves_nothing(self):
        with jobs.command("test --help"):
            pass
        self.assertEqual(jobs.every(), [])

    def test_stages_outside_a_command_and_with_the_gate_off_say_nothing(self):
        with jobs.stage("build"):
            jobs.plan("ktest")
        with mock.patch.dict(os.environ, {"OURS_GATE": "0"}), jobs.command("build"):
            with jobs.stage("build"):
                pass
        self.assertEqual(jobs.every(), [])

    def test_a_record_that_cannot_be_written_does_not_stop_the_work(self):
        blocked = Path(os.environ["OURS_GATE_DIR"]) / "jobs"
        blocked.write_text("not a directory")
        with jobs.command("build") as job:
            with jobs.stage("build"):
                pass
            job.status = 0
        self.assertEqual(jobs.every(), [])


if __name__ == "__main__":
    unittest.main()
