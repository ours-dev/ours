#!/usr/bin/env python3
"""Tests of the `./ours debug` line `./ours test` prints under a failure."""
from __future__ import annotations

import os
import sys
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.test import hint  # noqa: E402

ROOT = Path("/repo")
OUT = ROOT / "out/bringup.x86"


def serial(*lines: str) -> str:
    return "".join(f"[1 cpu0 info] {line}\n" for line in lines)


class Hint(unittest.TestCase):
    def setUp(self):
        patch = mock.patch.dict(os.environ, clear=True)
        patch.start()
        self.addCleanup(patch.stop)

    def test_a_failed_check_breaks_at_its_line(self):
        log = serial("ktest: RUN Steal.Idle",
                     "ktest: FAIL Steal.Idle ../../kernel/sched/test/steal_test.cpp:88: a == b",
                     "ktest: FAIL Steal.Idle ../../kernel/sched/test/steal_test.cpp:92: c",
                     "ktest: FAILED Steal.Idle (failed checks: 2)")
        self.assertEqual(hint.kernel_tests(ROOT, OUT, log),
                         ["./ours run debug --type 'ktest sel=Steal.Idle' --break steal_test.cpp:88"])

    def test_no_more_than_three_failed_tests_are_named(self):
        log = serial(*(f"ktest: FAIL Suite.Case{i} a/b.cpp:{i}: x" for i in range(5)))
        self.assertEqual(len(hint.kernel_tests(ROOT, OUT, log)), 3)

    def test_a_panic_stops_in_the_test_that_was_running(self):
        log = serial("ktest: RUN A.One", "ktest: PASSED A.One", "ktest: RUN A.Two",
                     "OURS KERNEL PANIC", "ktest: RUN A.One")
        self.assertEqual(hint.kernel_tests(ROOT, OUT, log),
                         ["./ours run debug --type 'ktest sel=A.Two' --break vpanic"])

    def test_nothing_is_suggested_for_a_failure_no_breakpoint_explains(self):
        self.assertEqual(hint.kernel_tests(ROOT, OUT, serial("ktest: RUN A.One")), [])

    def test_the_build_directory_and_the_machine_that_failed_are_kept(self):
        os.environ.update(NUMA="1", SMP="8", DISK="/tmp/a disk")
        line = hint.boot(ROOT, ROOT / "out/bringup.x86/verify-numa", "dbg")
        self.assertEqual(line, "OUT=out/bringup.x86/verify-numa SMP=8 NUMA=1 DISK='/tmp/a disk' "
                               "./ours run debug --break vpanic")

    def test_the_rel_image_is_named(self):
        self.assertEqual(hint.boot(ROOT, OUT, "rel"),
                         "./ours run debug bringup x86 dbg.0 --break vpanic")


if __name__ == "__main__":
    unittest.main()
