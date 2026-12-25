#!/usr/bin/env python3
"""Tests of `./ours out` (build/outdirs.py), on throwaway trees."""
from __future__ import annotations

import contextlib
import io
import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.build import outdirs  # noqa: E402
from ours.emu import instances as emu_instances  # noqa: E402

DAY = 24 * 3600


class Outdirs(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name).resolve()
        self.trees = [self.base, self.base / ".worktrees/side"]
        for patch in (mock.patch.object(outdirs, "worktrees", return_value=self.trees),
                      mock.patch.object(outdirs, "WORTH_NAMING", 0),
                      mock.patch.dict(os.environ, {"OURS_GATE_DIR": str(self.base / "gate")})):
            patch.start()
            self.addCleanup(patch.stop)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(self.base)
        self.big = self.build("out/big", bytes_=3 << 20, days=0)
        self.old = self.build("out/old", bytes_=1 << 20, days=40)
        self.side = self.build(".worktrees/side/out/bringup.x86", bytes_=2 << 20, days=20)
        self.hangs = self.base / "out/hangs"
        self.hangs.mkdir()
        (self.hangs / "a.log").write_bytes(b"x" * (1 << 20))

    def build(self, path: str, bytes_: int, days: int) -> Path:
        directory = self.base / path
        directory.mkdir(parents=True)
        (directory / "object.o").write_bytes(os.urandom(bytes_))
        for name in ("args.gn", ".ninja_log"):
            (directory / name).write_text("")
            stamp = time.time() - days * DAY
            os.utime(directory / name, (stamp, stamp))
        return directory

    def run_out(self, *argv: str) -> tuple[int, str]:
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed), contextlib.redirect_stderr(printed):
            status = outdirs.main(list(argv))
        return status, printed.getvalue()

    def left(self) -> list[bool]:
        return [d.exists() for d in (self.big, self.old, self.side, self.hangs)]

    def test_every_trees_build_directories_are_listed_largest_first(self):
        status, printed = self.run_out()
        self.assertEqual(status, 0, printed)
        listing, others = printed.split("not build directories")
        places = [listing.index(name) for name in ("out/big", ".worktrees/side/out/bringup.x86", "out/old")]
        self.assertEqual(places, sorted(places))
        self.assertIn("40d", listing)
        self.assertIn("3 build directories", listing)
        self.assertIn("out/hangs", others)

    def test_nothing_is_deleted_without_yes(self):
        status, printed = self.run_out("rm", "out/big", "out/old")
        self.assertEqual(status, 0, printed)
        self.assertIn("--yes", printed)
        self.assertIn("out/old", printed)
        self.assertEqual(self.left(), [True, True, True, True])

    def test_the_named_ones_are_deleted(self):
        status, printed = self.run_out("rm", "out/old", str(self.side), "--yes")
        self.assertEqual(status, 0, printed)
        self.assertEqual(self.left(), [True, False, False, True])

    def test_what_is_not_a_build_directory_stops_the_whole_command(self):
        for wrong in ("out/hangs", "out/nothing", "out", str(self.base)):
            status, printed = self.run_out("rm", "out/old", wrong, "--yes")
            self.assertEqual(status, 1, printed)
            self.assertIn("not a build directory", printed)
        self.assertEqual(self.left(), [True, True, True, True])

    def test_the_old_ones_are_chosen_by_age(self):
        status, printed = self.run_out("rm", "--older-than", "14", "--yes")
        self.assertEqual(status, 0, printed)
        self.assertEqual(self.left(), [True, False, False, True])

    def test_rm_needs_names_or_an_age(self):
        for argv in (("rm", "--yes"), ("rm", "out/old", "--older-than", "1")):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                outdirs.main(list(argv))
        self.assertEqual(self.left(), [True, True, True, True])

    def test_a_directory_a_process_works_in_is_kept(self):
        worker = subprocess.Popen(["/bin/sleep", "30"], cwd=self.old)
        self.addCleanup(worker.wait)
        self.addCleanup(worker.kill)
        self.assertIn("in use", self.run_out()[1])
        status, printed = self.run_out("rm", "out/old", "--yes")
        self.assertEqual(status, 1, printed)
        status, printed = self.run_out("rm", "--older-than", "14", "--yes")
        self.assertEqual(status, 0, printed)
        self.assertEqual(self.left(), [True, True, False, True])

    def test_a_directory_an_emulator_boots_from_is_kept(self):
        record = emu_instances.publish("demo", {"name": "demo", "state": "active", "pid": os.getpid(),
                                                "tree": str(self.base), "image": "out/old/kernel.obi"})
        self.addCleanup(record.path.unlink)
        status, printed = self.run_out("rm", "out/old", "--yes")
        self.assertEqual(status, 1, printed)
        self.assertIn("in use", printed)
        self.assertEqual(self.left(), [True, True, True, True])


class Worktrees(unittest.TestCase):
    def test_every_worktree_of_the_repository_is_one(self):
        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary).resolve()
            git = ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-C", str(base)]
            for words in (["init", "-q"], ["commit", "-q", "--allow-empty", "-m", "one"],
                          ["worktree", "add", "-q", "side", "-b", "side"]):
                subprocess.run([*git, *words], check=True, capture_output=True)
            self.assertEqual(outdirs.worktrees(base / "side"), [base, base / "side"])


if __name__ == "__main__":
    unittest.main()
