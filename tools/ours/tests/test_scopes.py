#!/usr/bin/env python3
"""Module-scoped ktest selection and build/test_scopes.json invariants
(.agents/tasks/scoped-verify/DESIGN.md)."""
from __future__ import annotations

import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours import ROOT  # noqa: E402
from ours.common.gitdiff import git_env  # noqa: E402
from ours.test import scopes  # noqa: E402

KTEST_SUITE = re.compile(r"^\s*KTEST(?:_F|_P|_T|_F_P)?\(\s*(\w+)\s*,", re.M)


class ScopeResolution(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.write("build/test_scopes.json", json.dumps({
            "smoke": ["Ktest", "Port"],
            "userspace_only_paths": [
                "system/app/",
                "system/driver/",
                "system/lib/loop/",
                "system/user_executable.gni",
            ],
            "scopes": [
                {"name": "mm", "paths": ["kernel/mm/"], "suites": ["VmoZero", "PageQueues"]},
                {"name": "object", "paths": ["kernel/object/"], "suites": ["Port", "Resource"]},
                {"name": "sync", "paths": ["kernel/kernel/sync/", "kernel/kernel/task/wait_queue.cpp"],
                 "suites": ["MutexPi", "WaitQueue"]},
                {"name": "sched", "paths": ["kernel/kernel/task/"], "suites": ["Steal", "Preempt"]},
            ],
            "host_only_paths": ["tests/"],
            "modules": [
                {"name": "page_queues", "paths": ["kernel/mm/page_queues.cpp"],
                 "suites": ["PageQueues"], "host_prefixes": ["//kernel/mm/"]},
                {"name": "steal", "paths": ["kernel/kernel/task/steal_policy.cpp"],
                 "suites": ["Steal"]},
            ],
        }))
        self.write("kernel/tests/steal_test.cpp", '#include "sched_access.hpp"\nKTEST(Steal, One) {}\n')
        self.write("kernel/tests/preempt_test.cpp", '#include "sched_access.hpp"\nKTEST(Preempt, One) {}\n')
        self.write("kernel/tests/port_test.cpp", "KTEST(Port, One) {}\n")
        self.write("kernel/tests/sched_access.hpp", "struct Access {};\n")
        self.declared = scopes.load(self.root)

    def write(self, rel: str, text: str) -> None:
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def test_empty_boot_paths_runs_no_ktest(self):
        result = scopes.resolve(self.root, [], self.declared)
        self.assertEqual(result, scopes.KtestPlan("none", (), ()))

    def test_userspace_only_changes_run_no_ktest(self):
        result = scopes.resolve(
            self.root,
            ["system/driver/pc-ps2/pc_ps2.cpp", "system/lib/loop/src/loop.cpp",
             "system/user_executable.gni"],
            self.declared,
        )
        self.assertEqual(result.mode, "none")
        self.assertEqual(result.suites, ())
        self.assertEqual(result.reasons, ("userspace-only",))

    def test_single_kernel_module_runs_only_its_suites(self):
        result = scopes.resolve(self.root, ["kernel/mm/pmm.cpp"], self.declared)
        self.assertEqual(result.mode, "suites")
        self.assertEqual(result.suites, ("PageQueues", "VmoZero"))
        self.assertEqual(result.reasons, ("mm",))

    def test_overlapping_paths_union_matching_scopes(self):
        result = scopes.resolve(self.root, ["kernel/kernel/task/wait_queue.cpp"], self.declared)
        self.assertEqual(result.mode, "suites")
        self.assertEqual(result.suites, ("MutexPi", "Preempt", "Steal", "WaitQueue"))
        self.assertEqual(result.reasons, ("sync", "sched"))

    def test_mixed_userspace_and_kernel_module_runs_module_suites(self):
        result = scopes.resolve(
            self.root,
            ["system/driver/pc-ps2/pc_ps2.cpp", "kernel/object/port.cpp"],
            self.declared,
        )
        self.assertEqual(result.mode, "suites")
        self.assertEqual(result.suites, ("Port", "Resource"))
        self.assertEqual(result.reasons, ("object",))

    def test_changed_kernel_test_runs_only_its_own_suites(self):
        result = scopes.resolve(self.root, ["kernel/tests/steal_test.cpp"], self.declared)
        self.assertEqual(result.mode, "suites")
        self.assertEqual(result.suites, ("Steal",))
        self.assertEqual(result.reasons, ("test:Steal",))

    def test_changed_test_helper_header_runs_including_test_suites(self):
        result = scopes.resolve(self.root, ["kernel/tests/sched_access.hpp"], self.declared)
        self.assertEqual(result.mode, "suites")
        self.assertEqual(result.suites, ("Preempt", "Steal"))
        self.assertEqual(result.reasons, ("test:Preempt", "test:Steal"))

    def test_foundational_or_unmapped_file_runs_smoke(self):
        for path in ("kernel/lib/heap/heap.cpp", "BUILD.gn", "system/lib/ustl/include/ustl/box.hpp"):
            with self.subTest(path=path):
                result = scopes.resolve(self.root, [path], self.declared)
                self.assertEqual(result.mode, "suites")
                self.assertEqual(result.suites, ("Ktest", "Port"))
                self.assertEqual(result.reasons, ("smoke",))

    def test_smoke_plan_helper(self):
        result = scopes.smoke_plan(self.declared)
        self.assertEqual(result, scopes.KtestPlan("suites", ("Ktest", "Port"), ("smoke",)))

    def test_internal_cpp_module_uses_fine_grained_dbg_only_tier(self):
        result = scopes.resolve(self.root, ["kernel/mm/page_queues.cpp"], self.declared)
        self.assertEqual(result.mode, "suites")
        self.assertEqual(result.suites, ("PageQueues",))
        self.assertEqual(result.reasons, ("mod:page_queues",))
        self.assertEqual(result.boots, ("dbg",))
        self.assertEqual(result.host_prefixes, ("//kernel/mm/",))

    def test_header_change_widens_from_module_to_full_subsystem_scope(self):
        result = scopes.resolve(self.root, ["kernel/mm/page_queues.hpp"], self.declared)
        self.assertEqual(result.mode, "suites")
        self.assertEqual(result.suites, ("PageQueues", "VmoZero"))
        self.assertEqual(result.reasons, ("mm",))
        self.assertEqual(result.boots, ("dbg", "rel"))
        self.assertIsNone(result.host_prefixes)

    def test_integration_mode_widens_internal_cpp_to_full_subsystem_scope(self):
        result = scopes.resolve(
            self.root, ["kernel/mm/page_queues.cpp"], self.declared, integration=True
        )
        self.assertEqual(result.mode, "suites")
        self.assertEqual(result.suites, ("PageQueues", "VmoZero"))
        self.assertEqual(result.reasons, ("mm",))
        self.assertEqual(result.boots, ("dbg", "rel"))
        self.assertIsNone(result.host_prefixes)

    def test_host_only_paths_skip_qemu_boots_and_scope_host_tests(self):
        result = scopes.resolve(
            self.root,
            ["kernel/lib/obi/cli/pack.cpp", "kernel/mm/tests/frame_buddy_smoke.cpp"],
            self.declared,
        )
        self.assertEqual(result.mode, "none")
        self.assertEqual(result.suites, ())
        self.assertEqual(result.reasons, ("host-only",))
        self.assertEqual(result.boots, ())
        self.assertEqual(result.host_prefixes, ("//kernel/lib/obi/", "//kernel/mm/"))

    def test_filter_host_tests_matches_gn_prefixes(self):
        all_tests = [
            ("//kernel/mm/tests:buddy(//build/toolchain/ours:host)", "host/buddy"),
            ("//kernel/lib/obi/test:smoke(//build/toolchain/ours:host)", "host/smoke"),
            ("//system/lib/ustl/test:rc(//build/toolchain/ours:host)", "host/rc"),
        ]
        filtered = scopes.filter_host_tests(all_tests, ("//kernel/mm/",))
        self.assertEqual(filtered, [all_tests[0]])
        self.assertEqual(scopes.filter_host_tests(all_tests, ()), [])
        self.assertEqual(scopes.filter_host_tests(all_tests, None), all_tests)

    def test_validation_rejects_broken_declarations(self):
        bad_cases = [
            {"smoke": [], "userspace_only_paths": [], "scopes": []},
            {"smoke": ["A"], "userspace_only_paths": [], "scopes": [
                {"name": "x", "paths": ["a/"], "suites": ["A"]},
                {"name": "x", "paths": ["b/"], "suites": ["B"]},
            ]},
            {"smoke": ["A"], "userspace_only_paths": [], "scopes": [
                {"name": "x", "paths": [], "suites": ["A"]},
            ]},
            {"smoke": ["A"], "userspace_only_paths": [], "scopes": [
                {"name": "x", "paths": ["a/"], "suites": []},
            ]},
        ]
        for data in bad_cases:
            with self.subTest(data=data):
                self.write("build/test_scopes.json", json.dumps(data))
                with self.assertRaises(scopes.ScopeError):
                    scopes.load(self.root)


class RepoScopesInvariants(unittest.TestCase):
    """The repository's real build/test_scopes.json stays complete and valid."""

    def setUp(self):
        self.declared = scopes.load(ROOT)
        self.defined = {
            suite
            for path in (ROOT / "kernel/tests").glob("*.cpp")
            for suite in KTEST_SUITE.findall(path.read_text(errors="ignore"))
        }

    def test_every_kernel_test_suite_belongs_to_a_scope(self):
        mapped = {suite for scope in self.declared.scopes for suite in scope.suites}
        self.assertEqual(self.defined - mapped, set(),
                         "unmapped kernel test suites; add them to build/test_scopes.json")

    def test_every_declared_suite_exists_in_kernel_tests(self):
        referenced = (
            set(self.declared.smoke)
            | {suite for scope in self.declared.scopes for suite in scope.suites}
            | {suite for mod in self.declared.modules for suite in mod.suites}
        )
        self.assertEqual(referenced - self.defined, set(),
                         "stale suite names in build/test_scopes.json")

    def test_every_declared_path_exists(self):
        tracked = subprocess.run(
            ["git", "ls-files", "-z"], cwd=ROOT, check=True,
            capture_output=True, text=True, env=git_env(),
        ).stdout.split("\0")
        tracked_set = {p for p in tracked if p}
        all_paths = (
            list(self.declared.userspace_only_paths)
            + list(self.declared.host_only_paths)
            + [p for scope in self.declared.scopes for p in scope.paths]
            + [p for mod in self.declared.modules for p in mod.paths]
        )
        missing = []
        for entry in all_paths:
            if entry.endswith("/"):
                if not any(p.startswith(entry) or p == entry[:-1] for p in tracked_set):
                    missing.append(entry)
            elif entry not in tracked_set and not (ROOT / entry).exists():
                missing.append(entry)
        self.assertEqual(missing, [], "stale paths in build/test_scopes.json")


if __name__ == "__main__":
    unittest.main()
