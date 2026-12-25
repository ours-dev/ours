#!/usr/bin/env python3
"""Tests of `./ours test`'s --repeat and of the flags that shape the machine."""
from __future__ import annotations

import contextlib
import io
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS = Path(__file__).resolve().parent
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.test import run as test_run  # noqa: E402
from ours.test import selection as named_tests  # noqa: E402

PROGRAM = "//a:t(//build/toolchain/ours:host)"
KNOBS = ("SMP", "MEM", "NUMA", "MEMLESS", "SLIT", "DISK")
PROFILES = [
    {"name": "default", "run": ["host", "dbg", "rel", "ktest"]},
    {"name": "small", "smp": 2, "mem": 128, "run": ["dbg", "rel"]},
    {"name": "numa", "numa": 1, "gn_args": ["mm_numa=true"],
     "run": ["dbg", "ktest"]},
    {"name": "tsan", "run": ["host-tsan"]},
]


class Base(unittest.TestCase):
    """test_run.main() over a host program that records each of its runs and
    fails on the run named in `fail_on`, with no build and no QEMU."""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.out = Path(temporary.name).resolve()
        self.ran = self.out / "ran"
        (self.out / "build").mkdir()
        (self.out / "build/profiles.json").write_text(json.dumps({"profiles": PROFILES,
                                                                  "sets": []}))
        self.fail_on = self.out / "fail-on"
        program = self.out / "program"
        program.write_text(f"#!/bin/sh\necho run >> '{self.ran}'\n"
                           f"[ \"$(wc -l < '{self.ran}' | tr -d ' ')\" != "
                           f"\"$(cat '{self.fail_on}' 2>/dev/null)\" ]\n")
        program.chmod(0o755)
        self.seen: list[dict] = []  # the machine each kernel run was given
        self.kernel = mock.Mock(side_effect=self.ktest)
        self.debugger = mock.Mock(return_value=True)
        self.build = mock.Mock(return_value=True)
        self.numa_build = True
        found = ([(PROGRAM, "program")], {PROGRAM: ["S.Host"]}, ["S.Kernel"])
        for patch in (mock.patch.dict(os.environ, {"OURS_GATE": "0"}),
                      mock.patch.object(test_run, "build", self.build),
                      mock.patch.object(test_run, "repo_root", return_value=self.out),
                      mock.patch.object(named_tests, "discover", return_value=found),
                      mock.patch.object(test_run, "run_kernel_tests", self.kernel),
                      mock.patch.object(test_run, "run_debugger_check", self.debugger),
                      mock.patch.object(test_run, "builds_numa", lambda *_: self.numa_build)):
            patch.start()
            self.addCleanup(patch.stop)
        for knob in KNOBS:
            os.environ.pop(knob, None)

    def ktest(self, *args, **kwargs) -> bool:
        self.seen.append({knob: os.environ[knob] for knob in KNOBS if knob in os.environ})
        return True

    def main(self, *arguments) -> tuple[int, str]:
        with contextlib.redirect_stdout(io.StringIO()) as said:
            status = test_run.main(["--out", str(self.out), *arguments])
        return status, said.getvalue()

    def runs(self) -> int:
        return len(self.ran.read_text().splitlines())


class Repeat(Base):
    def test_it_stops_at_the_first_run_that_fails(self):
        self.fail_on.write_text("3")
        status, said = self.main("S.Host", "--repeat", "5")
        self.assertEqual((status, self.runs()), (1, 3))
        self.assertIn("run 3 of 5 failed", said)

    def test_every_run_passing_passes_and_the_build_is_made_once(self):
        status, said = self.main("S.Host", "S.Kernel", "--repeat", "3")
        self.assertEqual((status, self.runs(), self.kernel.call_count), (0, 3, 3), said)
        self.assertIn("3 of 3", said)
        self.assertEqual(self.build.call_count, 1)

    def test_one_run_says_nothing_about_repeating(self):
        _, said = self.main("S.Host")
        self.assertNotIn("repeat", said)

    def test_the_whole_check_repeats_its_boots_until_one_fails(self):
        verdicts = iter([True, True, True, False])  # dbg, rel; then dbg, rel

        class Boot:
            def __init__(self, tag, *_):
                self.tag, self.image = tag, mock.Mock(is_file=lambda: True)

            def start(self): pass
            def poll(self): return True
            def finish(self): pass
            def report(self): return next(verdicts)

        with mock.patch.object(test_run, "Boot", Boot):
            status, said = self.main("--no-host-tests", "--repeat", "9")
        self.assertEqual(status, 1, said)
        self.assertIn("run 2 of 9 failed", said)

    def test_no_runs_at_all_is_refused(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            self.main("S.Host", "--repeat", "0")


class Machine(Base):
    def test_the_flags_are_what_the_boot_scripts_read(self):
        disk = self.out / "disk.img"
        disk.write_text("")
        self.main("S.Kernel", "--smp", "2", "--mem", "1024", "--disk", str(disk))
        self.assertEqual(self.seen, [{"SMP": "2", "MEM": "1024", "DISK": str(disk)}])

    def test_without_flags_the_environment_is_left_alone(self):
        os.environ["SMP"] = "6"
        self.main("S.Kernel")
        self.assertEqual(self.seen, [{"SMP": "6"}])

    def test_numa_alone_means_the_designed_four_node_machine(self):
        self.main("S.Kernel", "--numa")
        self.assertEqual(self.seen, [{"NUMA": "1"}])

    def test_a_name_after_numa_is_a_name_not_a_node_count(self):
        status, said = self.main("--numa", "S.Kernel")
        self.assertEqual((status, self.seen), (0, [{"NUMA": "1"}]), said)

    def test_numa_builds_where_the_numa_profile_does(self):
        self.main("S.Kernel", "--numa", "2", "--slit")
        (_, out, _), options = self.build.call_args
        self.assertEqual(out, self.out / "verify-numa")
        self.assertEqual(options["gn_args"], ("mm_numa=true",))
        self.assertEqual(self.seen, [{"NUMA": "2", "SLIT": "1"}])

    def test_numa_on_a_kernel_built_without_it_is_a_failure_not_a_pass(self):
        self.numa_build = False
        status, said = self.main("S.Kernel", "--numa")
        self.assertEqual(status, 1)
        self.assertIn("mm_numa", said)
        self.kernel.assert_not_called()

    def test_what_shapes_a_generated_machine_needs_one(self):
        for flags in (["--slit"], ["--memless", "1", "--numa"]):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                self.main("S.Kernel", *flags)

    def test_a_disk_that_is_not_there_is_refused(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            self.main("S.Kernel", "--disk", str(self.out / "absent.img"))


class Profile(Base):
    """What --profile boots, builds and runs. The images are not booted: Boot
    records which would have been."""

    def setUp(self):
        super().setUp()
        booted = self.booted = []

        class Boot:
            def __init__(self, tag, *_):
                self.tag, self.image = tag, mock.Mock(is_file=lambda: True)

            def start(self): booted.append((self.tag, os.environ.get("SMP")))
            def poll(self): return True
            def finish(self): pass
            def report(self): return True

        patch = mock.patch.object(test_run, "Boot", Boot)
        patch.start()
        self.addCleanup(patch.stop)

    def test_it_boots_its_machine_and_runs_only_what_it_lists(self):
        status, said = self.main("--profile", "small")
        self.assertEqual((status, self.booted), (0, [("dbg", "2"), ("rel", "2")]), said)
        self.assertEqual(self.seen, [])
        self.assertFalse(self.ran.exists())
        self.assertEqual(os.environ.get("MEM"), "128")

    def test_it_wins_over_the_environment_and_a_flag_wins_over_it(self):
        os.environ["SMP"] = "7"
        self.main("--profile", "small", "--mem", "256")
        self.assertEqual((os.environ["SMP"], os.environ["MEM"]), ("2", "256"))

    def test_a_build_of_its_own(self):
        status, said = self.main("--profile", "numa")
        self.assertEqual(status, 0, said)
        (_, out, _), options = self.build.call_args
        self.assertEqual((out, options["gn_args"]), (self.out / "verify-numa", ("mm_numa=true",)))
        # No host test in the list, so only what is booted is built.
        self.assertIn("products/bringup:bringup", options["targets"])
        self.assertEqual((self.kernel.call_count, self.debugger.call_count), (1, 1))

    def test_names_run_on_its_machine(self):
        self.main("--profile", "numa", "S.Kernel")
        self.assertEqual(self.seen, [{"NUMA": "1"}])

    def test_sanitized_host_tests_are_ninjas_to_run(self):
        with contextlib.redirect_stderr(io.StringIO()) as said, self.assertRaises(SystemExit):
            self.main("--profile", "tsan")
        self.assertIn("./ours test --profile tsan", said.getvalue())

    def test_an_unknown_profile_runs_nothing(self):
        with contextlib.redirect_stderr(io.StringIO()) as said, self.assertRaises(SystemExit):
            self.main("--profile", "nope")
        self.assertIn("small", said.getvalue())
        self.build.assert_not_called()


if __name__ == "__main__":
    unittest.main()
