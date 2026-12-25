#!/usr/bin/env python3
"""Tests of `./ours debug --break/--run`: what it asks the session for and what
it makes of the answer. The session itself runs against a kernel in
`./ours test`, through test/debugger.py."""
from __future__ import annotations

import contextlib
import io
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.emu import debug, gdb_session  # noqa: E402


def stop(reached=True, why="breakpoint 1.1", runs=()) -> dict:
    return {"vcpus": 4, "stops": [{"reached": reached, "why": why, "runs": list(runs)}]}


class Typed(unittest.TestCase):
    """The console's half of --type, with a kernel and an lldb of a script."""

    def test_a_kernel_test_is_over_at_its_summary_not_at_a_prompt(self):
        done = gdb_session.finished_by("ktest sel=Steal.*")
        self.assertIsNone(done.search("kshell> "))
        self.assertIsNotNone(done.search("ktest: SUMMARY ran=1 failed=0\n"))

    def test_other_commands_are_over_at_the_next_prompt(self):
        for command in ("help", "ktest sel=list"):
            self.assertIsNotNone(gdb_session.finished_by(command).search("x\nkshell> "))

    def test_a_panic_is_over_at_the_end_of_its_report(self):
        for command in ("crash", "ktest sel=all"):
            done = gdb_session.finished_by(command)
            self.assertIsNone(done.search("OURS KERNEL PANIC\n"))
            self.assertIsNotNone(done.search("--- end of recent log ---\n"))

    def test_the_line_is_typed_when_asked_and_reported_when_finished(self):
        with tempfile.TemporaryDirectory() as directory:
            booted, ask, done = (Path(directory) / name for name in ("booted", "ask", "done"))
            steps = [("boot\n--- end ---\n", None), ("kshell> ", lambda: ask.write_text("help")),
                     ("", None), ("help\nhelp  crash\nksh", None), ("ell> ", None)]
            typed, seen = [], []

            class Console:
                gone = False

                def take(self, _seconds):
                    if not steps:
                        return ""
                    text, then = steps.pop(0)
                    seen.append((booted.exists(), done.exists()))
                    if then:
                        then()
                    return text

                def type(self, line):
                    typed.append(line)

            lldb = mock.Mock(poll=lambda: None if steps else 0)
            guest = gdb_session.serve(Console(), lldb, booted, ask, done, timeout=60)
            self.assertEqual(typed, ["help"])
            self.assertTrue(booted.exists() and done.exists())
            self.assertEqual(seen[-1], (True, False))  # not before the prompt is whole
            self.assertEqual(guest, "help\nhelp  crash\nkshell> ")


class Once(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        base = Path(temporary.name)
        for name in ("kernel.obi", "vmours"):
            (base / name).write_text("")
        self.answer: dict | str = stop(runs=[["bt", True, "frame #0: vpanic"],
                                             ["cpus", True, "cpu running"]])
        self.session = mock.Mock(side_effect=lambda *a, **k: self.answer)
        for patch in (mock.patch.dict(os.environ, {"IMAGE": str(base / "kernel.obi"),
                                                   "ELF": str(base / "vmours"),
                                                   "OUT": str(base)}),
                      mock.patch.object(gdb_session, "session", self.session),
                      mock.patch.object(debug, "clear_port", self.fail)):
            patch.start()
            self.addCleanup(patch.stop)

    def run_debug(self, *argv: str) -> tuple[int, str]:
        said = io.StringIO()
        with contextlib.redirect_stdout(said):
            status = debug.main(list(argv))
        return status, said.getvalue()

    def asked(self) -> list[dict]:
        return self.session.call_args.kwargs["stops"]

    def test_a_breakpoint_runs_a_backtrace_then_what_was_named(self):
        status, said = self.run_debug("--break", "vpanic", "--run", "cpus")
        self.assertEqual(self.asked(), [{"breaks": ["vpanic"], "commands": ["bt", "cpus"]}])
        self.assertEqual(status, 0, said)
        for part in ("breakpoint 1.1", "(lldb) bt", "frame #0: vpanic", "(lldb) cpus"):
            self.assertIn(part, said)

    def test_commands_alone_run_at_the_end_of_the_boot(self):
        self.run_debug("--run", "nodes")
        self.assertEqual(self.asked(), [{"breaks": [], "commands": ["nodes"]}])

    def test_a_command_is_typed_after_the_boot_with_the_breakpoints_set(self):
        self.answer = {"vcpus": 4, "guest": "ktest: FAILED Steal.Idle\n",
                       "stops": [{"reached": True, "why": "the end of the boot", "runs": []},
                                 {"reached": True, "why": "breakpoint 1.1",
                                  "runs": [["bt", True, "frame #0: vpanic"]]}]}
        status, said = self.run_debug("--type", "ktest sel=Steal.*", "--break", "vpanic",
                                      "--run", "cpus")
        self.assertEqual(self.asked(), [
            {"breaks": [], "commands": []},
            {"breaks": ["vpanic"], "commands": ["bt", "cpus"], "type": "ktest sel=Steal.*"}])
        self.assertEqual(status, 0, said)
        for part in ("ktest: FAILED Steal.Idle", "breakpoint 1.1", "frame #0: vpanic"):
            self.assertIn(part, said)

    def test_a_typed_command_alone_is_enough_to_run_by_itself(self):
        self.run_debug("--type", "help")
        self.assertEqual(self.asked()[-1], {"breaks": [], "commands": [], "type": "help"})

    def test_a_machine_a_typed_line_takes_down_still_shows_what_it_said(self):
        self.answer = {"vcpus": 4, "stops": [], "error": "QEMU went away",
                       "guest": "OURS KERNEL PANIC\ncrash: deliberate\n"}
        status, said = self.run_debug("--type", "crash how=panic")
        self.assertEqual(status, 1)
        for part in ("crash: deliberate", "QEMU went away", "--break vpanic"):
            self.assertIn(part, said)

    def test_a_boot_that_never_ends_leaves_the_command_untyped(self):
        self.answer = stop(reached=False, why="the boot did not end within 60s",
                           runs=[["thread backtrace all", True, "frame #0: vpanic"]])
        status, said = self.run_debug("--type", "help")
        self.assertEqual(status, 1)
        self.assertIn("did not end", said)

    def test_a_place_never_reached_is_a_failure_that_shows_where_it_is(self):
        self.answer = stop(reached=False, why="never hit",
                           runs=[["thread backtrace all", True, "frame #0: idle"]])
        status, said = self.run_debug("--break", "vpanic")
        self.assertEqual(status, 1)
        self.assertIn("not reached", said)
        self.assertIn("frame #0: idle", said)

    def test_a_command_that_failed_is_a_failure(self):
        self.answer = stop(runs=[["cpus", False, "error: cpus: no target"]])
        self.assertEqual(self.run_debug("--run", "cpus")[0], 1)

    def test_a_session_that_could_not_run_says_why(self):
        self.answer = "QEMU exited before the boot ended"
        status, said = self.run_debug("--run", "cpus")
        self.assertEqual(status, 1)
        self.assertIn("QEMU exited", said)


if __name__ == "__main__":
    unittest.main()
