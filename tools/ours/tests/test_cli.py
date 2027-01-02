#!/usr/bin/env python3
"""Tests of tools/ours/cli.py: which commands each subcommand runs, and what the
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

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours import ROOT, cli, command  # noqa: E402
from ours.common import jobs  # noqa: E402
from ours.emu import qemu as qemu_boot  # noqa: E402

class Tests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        for tool in cli.REQUIRED_TOOLS:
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

        def call(words: str, module: str, arguments: list[str]) -> int:
            self.ran.append([module, *(part.replace(str(self.root), "$") for part in arguments)])
            return self.status

        printed = io.StringIO()
        with contextlib.redirect_stdout(printed), contextlib.redirect_stderr(printed):
            status = cli.main(list(argv), root=self.root, run=runner, call=call)
        return status, printed.getvalue()

    def tool(self, *words: str) -> list[str]:
        return [part.replace(str(self.root), "$") for part in command(*words, root=self.root)]

    def ninja(self, *targets: str) -> list[str]:
        return ["$/prebuilt/ninja/ninja", "-C", "$/out/bringup.x86", *targets]

    def test_the_gate_limits_a_build(self):
        self.put("out/bringup.x86/build.ninja")
        environment = {"OURS_GATE": "1", "CI": "", "OURS_GATE_HELD": "",
                       "OURS_GATE_DIR": str(self.root / "gate"), "OURS_BUILD_JOBS": "3"}
        with mock.patch.dict(os.environ, environment):
            self.assertEqual(self.run_cli("build")[0], 0)
        self.assertEqual(self.ran, [[*self.ninja(), "-j", "3"]])

    def recorded(self, *argv: str) -> dict:
        """The job that running |argv| leaves (common/jobs.py)."""
        with mock.patch.dict(os.environ, {"OURS_GATE": "1", "CI": "", "OURS_GATE_HELD": "",
                                          "OURS_GATE_DIR": str(self.root / "gate")}):
            os.environ.pop(jobs.VARIABLE, None)
            self.run_cli(*argv)
            (job,) = jobs.every()
        return job

    def test_a_build_is_one_job(self):
        job = self.recorded("build")
        self.assertEqual((job["command"], job["state"]), ("build", "passed"))
        self.assertEqual([(s["name"], s["state"]) for s in job["stages"]], [("build", "passed")])

    def test_a_build_that_fails_is_a_job_that_failed(self):
        self.put("out/bringup.x86/build.ninja")
        self.status = 1
        job = self.recorded("build")
        self.assertEqual((job["state"], job["stages"][0]["state"]), ("failed", "failed"))

    def test_the_command_is_as_it_was_typed(self):
        self.assertEqual(self.recorded("build", "--out", "out/two words")["command"],
                         "build --out 'out/two words'")

    def test_build_configures_a_new_directory_first(self):
        self.assertEqual(self.run_cli("build")[0], 0)
        self.assertEqual(self.ran, [
            self.tool("build", "config", "bringup.x86", "--out", "$/out/bringup.x86"),
            self.ninja(),
        ])

    def test_build_leaves_a_configured_directory_as_it_is(self):
        self.put("out/bringup.x86/build.ninja")
        self.run_cli("build")
        self.assertEqual(self.ran, [self.ninja()])

    def test_test_runs_the_boot_check(self):
        self.run_cli("test")
        self.assertEqual(self.ran, [["test.run", "--out", "$/out/bringup.x86"]])

    def test_flags_of_the_boot_check_keep_their_values_and_order(self):
        self.run_cli("test", "--smp", "8", "Steal.*", "--repeat", "3")
        self.assertEqual(self.ran[0][-5:], ["--smp", "8", "Steal.*", "--repeat", "3"])

    def test_the_help_of_test_names_the_flags_it_hands_on(self):
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed), self.assertRaises(SystemExit):
            cli.main(["test", "--help"], root=self.root)
        check = ROOT / "tools/ours/test/run.py"
        flags = re.findall(r'add_argument\("(--[a-z-]+)"', check.read_text())
        self.assertIn("--repeat", flags)
        for flag in set(flags) - {"--out", "--product", "--no-host-tests", "--ktest-skip"}:
            self.assertIn(flag, printed.getvalue())

    def test_check_alone_is_the_check_of_your_changes(self):
        self.assertEqual(cli.forwarded(["check", "--fix"]), ("check", "check.run", ["--fix"]))
        self.assertEqual(cli.forwarded(["check", "docs"]), ("check docs", "check.docs", []))

    def test_test_names_reach_the_boot_check(self):
        self.run_cli("test", "Steal.*", "//kernel/mm/tests:address-smoke")
        self.assertEqual(self.ran[0][-2:], ["Steal.*", "//kernel/mm/tests:address-smoke"])

    def test_coverage_is_a_gn_target(self):
        self.put("out/bringup.x86/build.ninja")
        self.run_cli("test", "cov")
        self.assertEqual(self.ran, [self.ninja("coverage")])

    def test_a_failing_step_stops_and_gives_its_status(self):
        self.status = 3
        self.assertEqual(self.run_cli("build")[0], 3)
        self.assertEqual(len(self.ran), 1)

    def test_a_missing_tool_is_named_before_anything_runs(self):
        (self.root / cli.REQUIRED_TOOLS[0]).unlink()
        status, printed = self.run_cli("build")
        self.assertEqual(status, 2)
        self.assertIn(cli.REQUIRED_TOOLS[0], printed)
        self.assertIn("./ours setup prebuilt", printed)
        self.assertEqual(self.ran, [])

    def make_bootable(self) -> None:
        self.put("out/bringup.x86/build.ninja")
        self.put("out/bringup.x86/kernel.dev.obi", "image")
        self.put("out/bringup.x86/" + qemu_boot.SHIM, "shim")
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
        # The firmware under the checkout's prebuilt/ is the macOS table's.
        with mock.patch.object(qemu_boot, "build_esp", self.fake_disk), \
                mock.patch.object(qemu_boot.platform, "system", return_value="Darwin"):
            self.assertEqual(self.run_cli("build", "package", "--tag", "ours:t")[0], 0)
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
        with mock.patch.object(qemu_boot, "build_esp", self.fake_disk):
            self.assertEqual(self.run_cli("build", "package", "--context-only")[0], 0)
        self.assertEqual(self.ran, [self.ninja()])

    def test_a_forwarded_command_runs_its_module_with_the_rest_as_given(self):
        self.assertEqual(self.run_cli("perf", "stats", "a.txt", "--help")[0], 0)
        self.run_cli("test", "ktest", "--out", "out/x", "vmosnapshot.test")
        self.assertEqual(self.ran, [
            ["perf.stats", "a.txt", "--help"],
            ["test.kshell", "--out", "out/x", "vmosnapshot.test"],
        ])

    def test_setup_runs_on_a_machine_with_no_tools(self):
        for tool in cli.REQUIRED_TOOLS:
            (self.root / tool).unlink()
        self.assertEqual(self.run_cli("setup", "prebuilt", "--check")[0], 0)
        self.assertEqual(self.ran, [["setup.fetch", "prebuilt", "--check"]])

    def test_a_forwarded_command_gives_its_status(self):
        self.status = 7
        self.assertEqual(self.run_cli("check", "api")[0], 7)

    def test_coverage_of_one_side_is_its_module(self):
        self.run_cli("test", "cov", "kernel", "--html")
        self.assertEqual(self.ran, [["coverage.kernel", "--html"]])

    def test_a_group_alone_lists_its_commands(self):
        status, printed = self.run_cli("perf")
        self.assertEqual(status, 2)
        self.assertIn("flamegraph", printed)
        self.assertEqual(self.ran, [])

    def test_the_help_lists_every_command_with_all(self):
        status, printed = self.run_cli("--help", "--all")
        self.assertEqual(status, 0)
        for words in cli.command_names():
            self.assertIn("ours " + " ".join(words), printed)

    def test_default_help_is_concise_and_run_group_help_lists_subcommands(self):
        status, brief = self.run_cli("--help")
        self.assertEqual(status, 0)
        for cmd in ("build", "test", "check", "commit", "merge", "run", "wt", "ticket", "perf", "setup"):
            self.assertIn(cmd, brief)
        self.assertNotIn("tools/ours/", brief)
        run_status, run_help = self.run_cli("run", "--help")
        self.assertEqual(run_status, 0)
        for sub in ("qemu", "start", "debug", "monitor", "disk"):
            self.assertIn(sub, run_help)
        bad_status, bad_out = self.run_cli("nope")
        self.assertEqual(bad_status, 2)
        self.assertIn("unknown command 'nope'", bad_out)
        self.assertIn("wt", bad_out)

    def test_setup_link_installs_and_removes_global_launcher(self):
        from ours.setup import link as setup_link

        bindir = self.root / "bin"
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(setup_link.main(["--dir", str(bindir)]), 0)
        launcher = bindir / "ours"
        self.assertTrue(launcher.is_file())
        self.assertTrue(setup_link.is_ours_launcher(launcher))
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(setup_link.main(["--dir", str(bindir), "--check"]), 0)
            self.assertEqual(setup_link.main(["--dir", str(bindir), "--uninstall"]), 0)
        self.assertFalse(launcher.exists())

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

    def ran_test_with(self, *rest: str) -> list[str]:
        return ["test.run", "--out", "$/out/bringup.x86", *rest]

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
        self.assertEqual(self.ran, [self.ran_test_with("--profile", "up", "--repeat", "3")])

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

    def test_every_command_names_a_module_that_is_there(self):
        for module, _ in [*cli.FORWARDS.values(), (cli.BUILTIN[0], ())]:
            self.assertTrue((ROOT / "tools/ours" / f"{module.replace('.', '/')}.py").is_file(), module)

    def test_a_module_runs_in_this_process_under_its_commands_name(self):
        seen = []
        module = mock.Mock()
        module.main = lambda argv: seen.append((argv, sys.argv[:])) or 5
        with mock.patch.object(sys, "argv", ["cli.py"]), \
             mock.patch.object(cli.importlib, "import_module", return_value=module) as imported:
            self.assertEqual(cli.main(["perf", "stats", "a.txt"]), 5)
        imported.assert_called_once_with("ours.perf.stats")
        self.assertEqual(seen, [(["a.txt"], ["ours perf stats", "a.txt"])])


if __name__ == "__main__":
    unittest.main()
