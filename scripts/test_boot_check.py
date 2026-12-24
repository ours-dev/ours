#!/usr/bin/env python3
"""Tests of boot_check.py's --repeat and of the flags that shape the machine."""
from __future__ import annotations

import contextlib
import io
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SCRIPTS = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPTS))
sys.path.insert(0, str(SCRIPTS.parent / ".agents/skills/verify/scripts"))
import boot_check  # noqa: E402
import named_tests  # noqa: E402

PROGRAM = "//a:t(//build/toolchain/ours:host)"
KNOBS = ("SMP", "MEM", "NUMA", "MEMLESS", "SLIT", "DISK")


class Base(unittest.TestCase):
    """boot_check.main() over a host program that records each of its runs and
    fails on the run named in `fail_on`, with no build and no QEMU."""

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.out = Path(temporary.name).resolve()
        self.ran = self.out / "ran"
        self.fail_on = self.out / "fail-on"
        program = self.out / "program"
        program.write_text(f"#!/bin/sh\necho run >> '{self.ran}'\n"
                           f"[ \"$(wc -l < '{self.ran}' | tr -d ' ')\" != "
                           f"\"$(cat '{self.fail_on}' 2>/dev/null)\" ]\n")
        program.chmod(0o755)
        self.seen: list[dict] = []  # the machine each kernel run was given
        self.kernel = mock.Mock(side_effect=self.ktest)
        self.build = mock.Mock(return_value=True)
        self.numa_build = True
        found = ([(PROGRAM, "program")], {PROGRAM: ["S.Host"]}, ["S.Kernel"])
        for patch in (mock.patch.dict(os.environ, {"OURS_GATE": "0"}),
                      mock.patch.object(boot_check, "build", self.build),
                      mock.patch.object(named_tests, "discover", return_value=found),
                      mock.patch.object(boot_check, "run_kernel_tests", self.kernel),
                      mock.patch.object(boot_check, "builds_numa", lambda *_: self.numa_build)):
            patch.start()
            self.addCleanup(patch.stop)
        for knob in KNOBS:
            os.environ.pop(knob, None)

    def ktest(self, *args, **kwargs) -> bool:
        self.seen.append({knob: os.environ[knob] for knob in KNOBS if knob in os.environ})
        return True

    def main(self, *arguments) -> tuple[int, str]:
        with contextlib.redirect_stdout(io.StringIO()) as said:
            status = boot_check.main(["--out", str(self.out), *arguments])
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

        with mock.patch.object(boot_check, "Boot", Boot):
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

    def test_numa_from_the_default_directory_uses_one_built_for_it(self):
        with mock.patch.object(boot_check, "repo_root", return_value=self.out), \
                contextlib.redirect_stdout(io.StringIO()):
            boot_check.main(["--out", "out/bringup.x86", "--numa", "2", "--slit", "S.Kernel"])
        (_, out, _), options = self.build.call_args
        self.assertEqual(out, self.out / "out/numa.x86")
        self.assertEqual(options["gn_args"], ["mm_numa=true"])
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


if __name__ == "__main__":
    unittest.main()
