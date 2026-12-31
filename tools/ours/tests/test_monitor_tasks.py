#!/usr/bin/env python3
"""Tests of tools/ours/monitor/tasks.py: what the monitor's page is told of the
builds and tests of this machine, and of who waits for a slot."""
from __future__ import annotations

import contextlib
import io
import json
import os
import subprocess
import sys
import tempfile
import threading
import unittest
import urllib.request
from pathlib import Path
from unittest import mock

TOOLS = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(TOOLS))
from ours import ROOT  # noqa: E402
from ours.common import host_gate, jobs  # noqa: E402
from ours.emu import instances  # noqa: E402
from ours.monitor import serve, tasks  # noqa: E402


class Base(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.top = Path(temporary.name).resolve()
        patch = mock.patch.dict(os.environ, {"OURS_GATE_DIR": str(self.top / "gate"),
                                             "OURS_QEMU_SLOTS": "2"})
        patch.start()
        self.addCleanup(patch.stop)
        for name in ("OURS_GATE", "OURS_GATE_HELD", "CI", jobs.VARIABLE):
            os.environ.pop(name, None)

    def pool(self, key: str) -> dict:
        return next(pool for pool in tasks.view()["pools"] if pool["key"] == key)


class View(Base):
    def test_an_idle_machine(self):
        view = tasks.view()
        self.assertEqual((view["queued"], view["running"], view["recent"], view["active"],
                          view["ahead"]), (0, [], [], [], []))
        self.assertEqual([(p["key"], p["slots"], p["waiting"]) for p in view["pools"]],
                         [("build", [None], []), ("qemu", [None, None], [])])

    def test_a_running_job_shows_what_it_does_and_what_is_to_come(self):
        with jobs.command("test --smp 1") as job:
            jobs.plan("build", "boot-dbg", "boot-rel", "ktest", "debugger")
            with jobs.stage("build"):
                pass
            jobs.begin("boot-dbg")
            jobs.skip("debugger", "passed-before")
            view = tasks.view()
            job.status = 1
        (running,) = view["running"]
        self.assertEqual((running["command"], running["place"], running["waiting"]),
                         ("test --smp 1", ROOT.name, None))
        self.assertEqual([(s["title"], s["state"]) for s in running["stages"]], [
            ("构建", "passed"), ("dbg 启动", "running"), ("rel 启动", "pending"),
            ("内核测试", "pending"), ("调试器检查", "skipped")])
        self.assertEqual(running["stages"][-1]["why"], "内容没变，之前通过过")
        self.assertEqual(view["active"], [{"title": "dbg 启动", "count": 1}])
        self.assertEqual(view["ahead"], [{"title": "rel 启动", "count": 1},
                                         {"title": "内核测试", "count": 1}])
        after = tasks.view()
        self.assertEqual((after["running"], after["active"], after["ahead"]), ([], [], []))
        self.assertEqual([job["state"] for job in after["recent"]], ["failed"])

    def test_the_newest_that_is_over_comes_first_and_twenty_are_shown(self):
        for number in range(tasks.RECENT + 2):
            with jobs.command(f"build {number}") as job:
                jobs.plan("build")
                job.status = 0
        recent = [job["command"] for job in tasks.view()["recent"]]
        self.assertEqual((len(recent), recent[0]), (tasks.RECENT, f"build {tasks.RECENT + 1}"))

    def test_there_are_words_for_every_stage_and_reason(self):
        self.assertEqual(set(tasks.STAGES), set(jobs.STAGES))
        self.assertEqual(set(tasks.REASONS), set(jobs.REASONS))

    def test_a_worktree_is_known_by_its_directory(self):
        (self.top / "feat-x/tools").mkdir(parents=True)
        (self.top / "feat-x/.git").write_text("gitdir: elsewhere\n")
        self.assertEqual(tasks.place(str(self.top / "feat-x/tools")), "feat-x")
        self.assertEqual(tasks.place("/gone/entirely"), "entirely")


class Queue(Base):
    def test_a_slot_names_the_job_that_holds_it(self):
        with jobs.command("build --out x"):
            jobs.plan("build")
            with host_gate.build():
                self.assertEqual(self.pool("build")["slots"],
                                 [{"place": ROOT.name, "what": "build --out x"}])

    def test_a_slot_of_an_emulator_says_what_started_it(self):
        """QEMU holds the slot its launcher took, and the launcher is gone."""
        with mock.patch.object(sys, "argv", ["ours emu", "start", "--name", "kmon"]):
            (slot,) = instances.acquire()
            child = instances.child_env({"OURS_EMU_NAME": "kmon"}, [slot])
        with mock.patch.object(instances.os, "getpid", return_value=1):
            record = instances.register(child)
        self.assertEqual(self.pool("qemu")["slots"][0],
                         {"place": ROOT.name, "what": "emu start --name kmon"})
        record.close()
        slot.close()

    def test_a_slot_of_a_command_that_records_nothing_is_still_taken(self):
        (slot,) = host_gate.acquire("build")
        self.assertEqual(self.pool("build")["slots"], [{"place": ROOT.name, "what": None}])
        slot.close()

    def test_a_job_that_waits_says_for_what(self):
        (slot,) = host_gate.acquire("build")
        code = (f"import sys; sys.path.insert(0, {str(TOOLS)!r})\n"
                "from ours.common import host_gate, jobs\n"
                "with jobs.command('check'):\n"
                "  jobs.plan('tidy')\n"
                "  with host_gate.build(), jobs.stage('tidy'):\n"
                "    print('in', flush=True); sys.stdin.read()\n")
        child = subprocess.Popen([sys.executable, "-c", code], stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.addCleanup(lambda: (child.kill(), child.communicate()))
        self.assertIn("waiting", child.stderr.readline())
        view = tasks.view()
        self.assertEqual((view["queued"], view["running"][0]["waiting"]), (1, "构建名额"))
        self.assertLessEqual(view["running"][0]["since"], view["now"])
        (waiting,) = self.pool("build")["waiting"]
        self.assertEqual((waiting["place"], waiting["what"]), (ROOT.name, "check"))
        slot.close()
        self.assertEqual(child.stdout.readline(), "in\n")
        view = tasks.view()
        self.assertEqual((view["queued"], view["running"][0]["waiting"]), (0, None))

    def test_an_emulator_that_waits_is_queued(self):
        record = instances.publish("waiting-1", {
            "name": "boot-1", "state": "waiting", "pid": 1, "holder": 1, "tree": "/x/feat-y",
            "what": "ours test --smp 1", "started": 5.0})
        self.assertEqual(self.pool("qemu")["waiting"],
                         [{"place": "feat-y", "what": "test --smp 1", "since": 5.0}])
        record.close()


class Served(Base):
    def test_the_page_can_ask_while_the_emulator_does_not_answer(self):
        monitor = mock.Mock(snapshot=mock.Mock(side_effect=OSError))
        server = serve.server(monitor, port=0)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(lambda: (server.shutdown(), server.server_close()))
        with jobs.command("build"), contextlib.redirect_stderr(io.StringIO()):
            jobs.plan("build")
            url = f"http://127.0.0.1:{server.server_address[1]}/tasks"
            with urllib.request.urlopen(url) as answer:
                body = json.load(answer)
        self.assertEqual(body["running"][0]["command"], "build")


if __name__ == "__main__":
    unittest.main()
