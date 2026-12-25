#!/usr/bin/env python3
"""Tests of tools/ours.py: which commands each subcommand runs, and what the
runtime image is built from. Nothing is built, booted or sent to Docker."""

from __future__ import annotations

import contextlib
import io
import json
import os
import re
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import ours  # noqa: E402

class Tests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        for tool in ours.REQUIRED_TOOLS:
            self.put(tool)
        self.out = self.root / "out/bringup.x86"
        self.ran: list[list[str]] = []
        self.status = 0
        self.directories: list[Path] = []
        # The commands themselves, without the gate's job limit
        # (test_the_gate_limits_a_build).
        patch = mock.patch.dict(os.environ, {"OURS_GATE": "0"})
        patch.start()
        self.addCleanup(patch.stop)

    def put(self, relative: str, text: str = "x") -> Path:
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def run_cli(self, *argv: str) -> tuple[int, str]:
        def runner(command: list[str], cwd: Path | None = None) -> int:
            self.ran.append([part.replace(str(self.root), "$") for part in command])
            if cwd:
                self.directories.append(cwd)
            return self.status

        printed = io.StringIO()
        with contextlib.redirect_stdout(printed), contextlib.redirect_stderr(printed):
            status = ours.main(list(argv), root=self.root, run=runner)
        return status, printed.getvalue()

    def ninja(self, *targets: str) -> list[str]:
        return ["$/prebuilt/ninja/ninja", "-C", "$/out/bringup.x86", *targets]

    def test_the_gate_limits_a_build(self):
        self.put("out/bringup.x86/build.ninja")
        environment = {"OURS_GATE": "1", "CI": "", "OURS_GATE_HELD": "",
                       "OURS_GATE_DIR": str(self.root / "gate"), "OURS_BUILD_JOBS": "3"}
        with mock.patch.dict(os.environ, environment):
            self.assertEqual(self.run_cli("build")[0], 0)
        self.assertEqual(self.ran, [[*self.ninja(), "-j", "3"]])

    def test_build_configures_a_new_directory_first(self):
        self.assertEqual(self.run_cli("build")[0], 0)
        self.assertEqual(self.ran, [
            [sys.executable, "$/tools/set.py", "bringup.x86", "--out", "$/out/bringup.x86"],
            self.ninja(),
        ])

    def test_build_leaves_a_configured_directory_as_it_is(self):
        self.put("out/bringup.x86/build.ninja")
        self.run_cli("build")
        self.assertEqual(self.ran, [self.ninja()])

    def test_test_runs_the_boot_check(self):
        self.run_cli("test")
        self.assertEqual(self.ran, [[
            sys.executable, "$/.agents/skills/verify/scripts/boot_check.py",
            "--out", "$/out/bringup.x86"]])

    def test_flags_of_the_boot_check_keep_their_values_and_order(self):
        self.run_cli("test", "--smp", "8", "Steal.*", "--repeat", "3")
        self.assertEqual(self.ran[0][-5:], ["--smp", "8", "Steal.*", "--repeat", "3"])

    def test_the_help_of_test_names_the_flags_it_hands_on(self):
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed), self.assertRaises(SystemExit):
            ours.main(["test", "--help"], root=self.root)
        check = Path(__file__).resolve().parent.parent / ".agents/skills/verify/scripts/boot_check.py"
        flags = re.findall(r'add_argument\("(--[a-z-]+)"', check.read_text())
        self.assertIn("--repeat", flags)
        for flag in set(flags) - {"--out", "--product", "--no-host-tests", "--ktest-skip"}:
            self.assertIn(flag, printed.getvalue())

    def test_check_alone_is_the_check_of_your_changes(self):
        self.assertEqual(ours.forwarded(["check", "--fix"]), ("scripts/check.py", ["--fix"]))
        self.assertEqual(ours.forwarded(["check", "docs"]), ("scripts/lint_docs.py", []))

    def test_test_names_reach_the_boot_check(self):
        self.run_cli("test", "Steal.*", "//kernel/mm/tests:address-smoke")
        self.assertEqual(self.ran[0][-2:], ["Steal.*", "//kernel/mm/tests:address-smoke"])

    def test_coverage_is_a_gn_target(self):
        self.put("out/bringup.x86/build.ninja")
        self.run_cli("coverage")
        self.assertEqual(self.ran, [self.ninja("coverage")])

    def test_a_failing_step_stops_and_gives_its_status(self):
        self.status = 3
        self.assertEqual(self.run_cli("build")[0], 3)
        self.assertEqual(len(self.ran), 1)

    def test_a_missing_tool_is_named_before_anything_runs(self):
        (self.root / ours.REQUIRED_TOOLS[0]).unlink()
        status, printed = self.run_cli("build")
        self.assertEqual(status, 2)
        self.assertIn(ours.REQUIRED_TOOLS[0], printed)
        self.assertIn("scripts/fetch_prebuilt.py", printed)
        self.assertEqual(self.ran, [])

    def make_bootable(self) -> None:
        self.put("out/bringup.x86/build.ninja")
        self.put("out/bringup.x86/kernel.dev.obi", "image")
        self.put("out/bringup.x86/" + ours.SHIM, "shim")
        self.put("prebuilt/qemu/share/qemu/edk2-x86_64-code.fd", "code")
        self.put("prebuilt/qemu/share/qemu/edk2-i386-vars.fd", "vars")
        self.put("docker/runtime.dockerfile", "FROM scratch\n")

    def fake_disk(self, work, shim, image, env):
        disk = work / "esp.img"
        work.mkdir(parents=True, exist_ok=True)
        disk.write_text(f"{shim.read_text()}+{image.read_text()}")
        return disk

    def test_the_runtime_image_is_built_from_the_disk_and_the_firmware(self):
        self.make_bootable()
        with mock.patch.object(ours.qemu_boot, "build_esp", self.fake_disk):
            self.assertEqual(self.run_cli("package", "--tag", "ours:t")[0], 0)
        context = self.out / "docker-runtime"
        self.assertEqual((context / "esp.img").read_text(), "shim+image")
        self.assertEqual((context / "code.fd").read_text(), "code")
        self.assertEqual((context / "vars.fd").read_text(), "vars")
        self.assertEqual(self.ran, [
            self.ninja(),
            ["docker", "build", "-t", "ours:t", "-f", "$/docker/runtime.dockerfile",
             "$/out/bringup.x86/docker-runtime"],
        ])

    def test_context_only_does_not_call_docker(self):
        self.make_bootable()
        with mock.patch.object(ours.qemu_boot, "build_esp", self.fake_disk):
            self.assertEqual(self.run_cli("package", "--context-only")[0], 0)
        self.assertEqual(self.ran, [self.ninja()])

    def test_a_forwarded_command_runs_its_script_with_the_rest_as_given(self):
        self.assertEqual(self.run_cli("perf", "stats", "a.txt", "--help")[0], 0)
        self.run_cli("ktest", "--out", "out/x", "vmosnapshot.test")
        self.assertEqual(self.ran, [
            [sys.executable, "$/scripts/perf_stats.py", "a.txt", "--help"],
            [sys.executable, "$/scripts/kshell_run.py", "--out", "out/x", "vmosnapshot.test"],
        ])

    def test_setup_runs_on_a_machine_with_no_tools(self):
        for tool in ours.REQUIRED_TOOLS:
            (self.root / tool).unlink()
        self.assertEqual(self.run_cli("setup", "prebuilt", "--check")[0], 0)
        self.assertEqual(self.ran, [[sys.executable, "$/scripts/fetch_prebuilt.py", "--check"]])

    def test_a_forwarded_command_gives_its_status(self):
        self.status = 7
        self.assertEqual(self.run_cli("docs")[0], 7)

    def test_coverage_of_one_side_is_the_script(self):
        self.run_cli("coverage", "kernel", "--html")
        self.assertEqual(self.ran, [[sys.executable, "$/scripts/cov_kernel.py", "--html"]])

    def test_a_group_alone_lists_its_commands(self):
        status, printed = self.run_cli("perf")
        self.assertEqual(status, 2)
        self.assertIn("flamegraph", printed)
        self.assertEqual(self.ran, [])

    def test_the_help_lists_every_forwarded_command(self):
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed), self.assertRaises(SystemExit):
            ours.main(["--help"], root=self.root)
        for words in ours.FORWARDS:
            self.assertIn(" ".join(words), printed.getvalue())

    def test_the_boot_check_takes_its_own_options(self):
        self.run_cli("test", "--only", "dbg")
        self.assertEqual(self.ran[0][-2:], ["--only", "dbg"])

    def declare(self):
        self.put("build/profiles.json", json.dumps({
            "profiles": [
                {"name": "default", "why": "the usual", "run": ["host", "dbg"]},
                {"name": "up", "smp": 1, "run": ["dbg"]},
                {"name": "asan", "run": ["host-asan"]},
                {"name": "tsan", "run": ["host-tsan"]},
            ],
            "sets": [{"name": "verify", "profiles": ["asan", "default", "up"]}]}))
        self.put("out/bringup.x86/build.ninja")

    def boot_check(self, *rest: str) -> list[str]:
        return [sys.executable, "$/.agents/skills/verify/scripts/boot_check.py",
                "--out", "$/out/bringup.x86", *rest]

    def test_list_names_the_profiles_and_the_sets(self):
        self.declare()
        status, printed = self.run_cli("test", "--list")
        self.assertEqual(status, 0)
        for word in ("default", "the usual", "up", "tsan", "verify"):
            self.assertIn(word, printed)
        self.assertEqual(self.ran, [])

    def test_a_profile_goes_to_the_boot_check_with_its_flags(self):
        self.declare()
        self.run_cli("test", "--profile", "up", "--repeat", "3")
        self.assertEqual(self.ran, [self.boot_check("--profile", "up", "--repeat", "3")])

    def test_sanitized_host_tests_are_their_ninja_step(self):
        self.declare()
        self.assertEqual(self.run_cli("test", "--profile", "tsan")[0], 0)
        self.assertEqual(self.ran, [self.ninja("build/verify:host_tests_tsan")])

    def test_a_set_is_its_ninja_group(self):
        self.declare()
        self.run_cli("test", "--profile", "verify")
        self.assertEqual(self.ran, [self.ninja("build/verify:verify")])

    def test_several_run_in_order_until_one_fails(self):
        self.declare()
        self.status = 4
        self.assertEqual(self.run_cli("test", "--profile", "asan,tsan", "--profile", "up")[0], 4)
        self.assertEqual(self.ran, [self.ninja("build/verify:host_tests_asan")])

    def test_an_unknown_name_runs_nothing(self):
        self.declare()
        status, printed = self.run_cli("test", "--profile", "asan,msan")
        self.assertEqual(status, 2)
        self.assertIn("msan", printed)
        self.assertIn("tsan", printed)
        self.assertEqual(self.ran, [])

    def test_a_set_and_a_sanitizer_profile_take_no_flags(self):
        self.declare()
        for argv in (["--profile", "verify", "--only", "dbg"], ["--profile", "tsan", "S.Case"]):
            self.assertEqual(self.run_cli("test", *argv)[0], 2, argv)
        self.assertEqual(self.ran, [])

    def test_options_nobody_reads_are_refused(self):
        for argv in (["build", "--nope"], ["test", "--list", "--only", "dbg"]):
            with self.assertRaises(SystemExit, msg=argv):
                self.run_cli(*argv)
        self.assertEqual(self.ran, [])

    def test_every_script_is_a_command_or_known_to_be_internal(self):
        scripts = {f"scripts/{path.name}" for path in (ours.ROOT / "scripts").glob("*.py")
                   if not path.name.startswith("test_")}
        forwarded = {script for script in ours.FORWARDS.values() if script.startswith("scripts/")}
        self.assertEqual(scripts - forwarded - set(ours.INTERNAL), set())
        for script in ours.FORWARDS.values():
            self.assertTrue((ours.ROOT / script).is_file(), script)

    def test_skills_and_guides_call_no_forwarded_script_directly(self):
        documents = [ours.ROOT / ".agents/TOOLS.md", ours.ROOT / ".agents/README.md",
                     *(ours.ROOT / ".agents/skills").rglob("*.md"),
                     *(ours.ROOT / "docs/guide").glob("*.md")]
        scripts = "|".join(re.escape(script) for script in
                           [*ours.FORWARDS.values(), ".agents/skills/verify/scripts/boot_check.py"])
        direct = [f"{path.name}: {match.group(0)}" for path in documents
                  for match in re.finditer(rf"python3 (?:{scripts})", path.read_text())]
        self.assertEqual(direct, [])


if __name__ == "__main__":
    unittest.main()
