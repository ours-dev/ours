#!/usr/bin/env python3
"""Tests of profiles.py: what build/profiles.json declares and what it refuses."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.test import profiles  # noqa: E402


class Base(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / "build").mkdir()

    def load(self, declared: list[dict], sets: list[dict] | None = None):
        (self.root / profiles.FILE).write_text(json.dumps({"profiles": declared,
                                                           "sets": sets or []}))
        return profiles.load(self.root)

    def refused(self, part: str, declared: list[dict], sets: list[dict] | None = None):
        with self.assertRaises(profiles.ProfileError) as caught:
            self.load(declared, sets)
        self.assertIn(part, str(caught.exception))


class Reading(Base):
    def test_a_profile_is_its_machine_its_build_and_what_it_runs(self):
        numa = self.load([{"name": "numa", "why": "nodes", "numa": 1, "mem": 1024,
                           "gn_args": ["mm_numa=true"], "run": ["dbg"]}]).get("numa")
        self.assertEqual((numa.machine, numa.gn_args, numa.boots),
                         ({"numa": 1, "mem": 1024}, ("mm_numa=true",), ("dbg",)))
        self.assertEqual(numa.sanitizers, ())

    def test_an_unknown_name_is_told_the_known_ones(self):
        declared = self.load([{"name": "up", "run": ["dbg"]}],
                             [{"name": "verify", "profiles": ["up"]}])
        with self.assertRaises(profiles.ProfileError) as caught:
            declared.get("upp")
        self.assertIn("up", str(caught.exception))
        self.assertIn("verify", str(caught.exception))

    def test_profiles_that_build_alike_share_a_directory(self):
        declared = self.load([{"name": "numa", "gn_args": ["mm_numa=true"], "run": ["dbg"]},
                              {"name": "numa-truncated", "gn_args": ["mm_numa=true"],
                               "run": ["dbg"]}])
        base = self.root / "out"
        self.assertEqual(declared.build_dir(base, ()), base)
        self.assertEqual(declared.build_dir(base, declared.get("numa-truncated").gn_args),
                         base / "verify-numa")
        self.assertEqual(declared.build_dir(base, ("a=1", 'b=["c"]')), base / "verify-a-1-b-c")


class Refusals(Base):
    def test_what_is_misspelt_is_not_ignored(self):
        self.refused("cpus", [{"name": "a", "cpus": 2, "run": ["dbg"]}])
        self.refused("dgb", [{"name": "a", "run": ["dgb"]}])

    def test_the_kernels_tests_need_the_dbg_image(self):
        self.refused("dbg", [{"name": "a", "run": ["rel", "ktest"]}])
        self.refused("dbg", [{"name": "a", "run": ["ktest"]}])

    def test_a_console_command_is_no_run(self):
        # The kernel's tests run as "ktest"; no console command is a test.
        self.refused("pmnode.test", [{"name": "a", "run": ["dbg", "pmnode.test"]}])

    def test_sanitized_host_tests_are_a_profile_of_their_own(self):
        self.refused("host-asan", [{"name": "a", "run": ["host-asan", "dbg"]}])

    def test_names_are_one_each(self):
        self.refused("twice", [{"name": "a", "run": ["dbg"]}, {"name": "a", "run": ["rel"]}])
        self.refused("twice", [{"name": "a", "run": ["dbg"]}],
                     [{"name": "a", "profiles": ["a"]}])

    def test_a_set_names_profiles(self):
        self.refused("nope", [{"name": "a", "run": ["dbg"]}],
                     [{"name": "s", "profiles": ["nope"]}])

    def test_a_sets_boots_are_the_first_of_the_file(self):
        # GN chains the boots in the file's order, so a set that skipped one
        # would pull it in.
        declared = [{"name": name, "run": ["dbg"]} for name in ("a", "b", "c")]
        self.load(declared, [{"name": "s", "profiles": ["a", "b"]}])
        self.refused("first", declared, [{"name": "s", "profiles": ["a", "c"]}])


class Declared(unittest.TestCase):
    def test_the_repositorys_own_file_is_valid(self):
        declared = profiles.load(SCRIPTS.parents[2])
        self.assertEqual(declared.get("default").machine, {})
        self.assertIn("verify", declared.sets)
        self.assertLess(set(declared.sets["verify"]), set(declared.sets["full"]))


if __name__ == "__main__":
    unittest.main()
