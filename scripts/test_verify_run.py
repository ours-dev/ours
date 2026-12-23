"""Tests for build/verify/run.py, what the //build/verify actions run."""

from __future__ import annotations

import os
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "build/verify"))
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


if __name__ == "__main__":
    unittest.main()
