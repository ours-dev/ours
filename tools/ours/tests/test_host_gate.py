#!/usr/bin/env python3
"""Tests of tools/ours/common/host_gate.py: the slots shared by every worktree."""
from __future__ import annotations

import contextlib
import io
import os
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.common import host_gate  # noqa: E402


class Gate(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        patch = mock.patch.dict(os.environ, {"OURS_GATE_DIR": temporary.name,
                                             "OURS_QEMU_SLOTS": "2"})
        patch.start()
        self.addCleanup(patch.stop)
        for name in ("OURS_GATE", "OURS_GATE_HELD", "CI"):
            os.environ.pop(name, None)

    def waiter(self, count: int = 1):
        got: list = []

        def run():
            with contextlib.redirect_stderr(io.StringIO()):
                got.extend(host_gate.acquire("qemu", count))

        thread = threading.Thread(target=run, daemon=True)
        thread.start()
        return thread, got

    def assert_waits_then_gets(self, thread, got, release, count: int = 1):
        thread.join(0.6)
        self.assertTrue(thread.is_alive(), "got a slot that was not free")
        release()
        thread.join(5)
        self.assertEqual(len(got), count)
        for slot in got:
            slot.close()

    def test_a_full_pool_makes_the_next_wait(self):
        held = host_gate.acquire("qemu", 2)
        self.assert_waits_then_gets(*self.waiter(), held[0].close)
        held[1].close()

    def test_a_request_for_two_gets_both_or_waits(self):
        held = host_gate.acquire("qemu")
        self.assert_waits_then_gets(*self.waiter(2), held[0].close, count=2)

    def test_a_request_past_the_capacity_is_cut_to_it(self):
        slots = host_gate.acquire("qemu", 5)
        self.assertEqual(len(slots), 2)
        for slot in slots:
            slot.close()

    def test_a_child_that_inherited_a_slot_keeps_it(self):
        first, second = host_gate.acquire("qemu", 2)
        child = subprocess.Popen([sys.executable, "-c", "import sys; sys.stdin.read()"],
                                 stdin=subprocess.PIPE, pass_fds=[first.fileno()])
        first.close()

        def end():
            child.stdin.close()
            child.wait()

        self.assert_waits_then_gets(*self.waiter(), end)
        second.close()

    def test_nothing_is_taken_when_off_or_already_held(self):
        for name, value in (("OURS_GATE", "0"), ("CI", "true"), ("OURS_GATE_HELD", "qemu")):
            with mock.patch.dict(os.environ, {name: value}):
                self.assertEqual(host_gate.acquire("qemu"), [], name)

    def test_ninja_is_limited_by_the_slot_and_the_jobs_alone(self):
        # No lower scheduling class: it made a cached full build 1.7 times
        # as long.
        with host_gate.ninja("ninja", "out", "target") as command:
            self.assertEqual(command, ["ninja", "-C", "out", "-j", str(host_gate.build_jobs()),
                                       "target"])
            self.assertTrue(host_gate.held("build"))

    def test_the_build_lease_covers_the_children(self):
        with host_gate.build() as jobs:
            self.assertEqual(jobs, ["-j", str(host_gate.build_jobs())])
            self.assertTrue(host_gate.held("build"))
            with host_gate.build():  # a nested build does not wait for itself
                pass
        self.assertFalse(host_gate.held("build"))


if __name__ == "__main__":
    unittest.main()
