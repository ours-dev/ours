"""Tests for build/verify/run.py, what the //build/verify actions run."""

from __future__ import annotations

import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "build/verify"))
import run  # noqa: E402


class Tests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.out = Path(directory.name)
        self.stamp = self.out / "x.stamp"

    def program(self, name: str, status: int) -> str:
        path = self.out / name
        path.write_text(f"#!/bin/sh\necho ran {name}\nexit {status}\n")
        path.chmod(0o755)
        return name

    def test_all_pass_writes_the_stamp_and_names_the_binaries(self):
        tests = [("//a:one", self.program("one", 0)), ("//b:two", self.program("two", 0))]
        self.assertTrue(run.run_tests(self.out, tests, self.stamp, self.out / "d", [], {}))
        self.assertTrue(self.stamp.is_file())
        self.assertEqual((self.out / "d").read_text(), "x.stamp: one two\n")

    def test_a_failure_leaves_no_stamp_not_even_an_old_one(self):
        self.stamp.write_text("old")
        tests = [("//a:bad", self.program("bad", 3))]
        self.assertFalse(run.run_tests(self.out, tests, self.stamp, self.out / "d", [], {}))
        self.assertFalse(self.stamp.exists())

    def test_a_test_the_build_did_not_make_is_reported_not_raised(self):
        tests = [("//a:gone", "gone")]
        self.assertFalse(run.run_tests(self.out, tests, self.stamp, self.out / "d", [], {}))
        self.assertFalse(self.stamp.exists())

    def test_every_sanitizer_stops_at_its_first_report(self):
        env = run.sanitizer_env()
        for name in ("ASAN", "UBSAN", "TSAN", "TYSAN"):
            self.assertIn("halt_on_error=1", env[f"{name}_OPTIONS"])

    def test_no_tests_is_a_failure(self):
        self.assertFalse(run.run_tests(self.out, [], self.stamp, self.out / "d", [], {}))

    def test_command_gets_the_environment_and_decides_the_stamp(self):
        command = [sys.executable, "-c", "import os, sys; sys.exit(os.environ['SMP'] != '1')"]
        self.assertTrue(run.run_command(command, self.stamp, {"SMP": "1"}, self.out))
        self.assertTrue(self.stamp.is_file())
        self.assertFalse(run.run_command(command, self.stamp, {"SMP": "2"}, self.out))
        self.assertFalse(self.stamp.exists())

    def test_a_boot_is_a_profile_and_takes_no_machine_from_the_shell(self):
        with mock.patch.dict(os.environ, {"SMP": "7", "NUMA": "1", "HOME": "/h"}), \
                mock.patch.object(run, "run_command", return_value=True) as ran:
            run.boot(self.out, "up", self.stamp)
        command, _, env, _ = ran.call_args[0]
        self.assertIn("up", command[command.index("--profile") + 1:][:1])
        self.assertIn("--all", command)
        self.assertEqual((env.get("SMP"), env.get("NUMA"), env.get("HOME")), (None, None, "/h"))

    def test_unchanged_images_are_not_booted_again(self):
        image = self.out / "kernel.obi"
        image.write_bytes(b"one")
        record = self.out / "record"
        self.assertFalse(run.already_passed(record, [image]))
        run.record_pass(record, [image])
        os.utime(image)  # A newer time with the same bytes is the same image.
        self.assertTrue(run.already_passed(record, [image]))
        image.write_bytes(b"two")
        self.assertFalse(run.already_passed(record, [image]))

    def test_a_changed_profile_is_booted_again(self):
        image = self.out / "kernel.obi"
        image.write_bytes(b"one")
        record = self.out / "record"
        run.record_pass(record, [image], "numa=1")
        self.assertTrue(run.already_passed(record, [image], "numa=1"))
        self.assertFalse(run.already_passed(record, [image], "numa=33"))


if __name__ == "__main__":
    unittest.main()
