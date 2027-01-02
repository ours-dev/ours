#!/usr/bin/env python3
"""`./ours commit` runs what the changes call for and no less
(.agents/tasks/tiered-verify/DESIGN.md)."""
from __future__ import annotations

import contextlib
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours import commit  # noqa: E402
from ours.common import jobs  # noqa: E402
from ours.common.gitdiff import git_env  # noqa: E402
from ours.test import ledger, plan  # noqa: E402
from ours.test import run as test_run  # noqa: E402

NOTHING, BOOT, TOOLS = frozenset(), frozenset({"boot"}), frozenset({"tools"})
EVERYTHING = BOOT | TOOLS


class Repository(unittest.TestCase):
    """A small checkout with one commit, a configured build and its own record
    of passes."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve() / "repo"
        self.root.mkdir()
        patch = mock.patch.dict(os.environ, {"OURS_VERIFIED_DIR": f"{directory.name}/passes"})
        patch.start()
        self.addCleanup(patch.stop)
        for name in ledger.MACHINE_ENV:
            os.environ.pop(name, None)
        self.write("build/profiles.json", json.dumps({
            "profiles": [{"name": "default", "run": ["host", "dbg", "rel", "ktest"]}],
            "sets": []}))
        self.write("build/test_scopes.json", json.dumps({
            "smoke": ["Ktest", "Port"],
            "userspace_only_paths": ["system/driver/"],
            "scopes": [
                {"name": "mm", "paths": ["kernel/mm/"], "suites": ["PageQueues", "VmoZero"]},
                {"name": "object", "paths": ["kernel/object/"], "suites": ["Port"]},
            ],
        }))
        self.write(".gitignore", "out/\n")
        self.write("kernel/a.cpp", "int a = 1;\n")
        self.write("kernel/mm/pmm.cpp", "int p = 1;\n")
        self.write("system/driver/kbd.cpp", "int k = 1;\n")
        self.write("kernel/tests/slow_test.cpp", "KTEST(Slow, One) {}\n")
        self.write("docs/x.md", "# x\n")
        self.write("tools/ours/perf/p.py", "x = 1\n")
        self.write("out/bringup.x86/args.gn", 'target_cpu = "x86"\n')
        self.git("init", "-q")
        self.git("config", "user.email", "a@b")
        self.git("config", "user.name", "a")
        self.git("add", "-A")
        self.git("commit", "-qm", "first")

    def write(self, name: str, text: str) -> None:
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def git(self, *arguments: str) -> str:
        return subprocess.run(["git", *arguments], cwd=self.root, check=True,
                              capture_output=True, text=True, env=git_env()).stdout


class Needs(unittest.TestCase):
    def test_each_kind_of_file(self):
        for path, needs in {
            "docs/changes/261224/mm.md": NOTHING,
            "docs/perf/x.csv": NOTHING,
            ".agents/skills/verify/SKILL.md": NOTHING,
            ".claude/settings.json": NOTHING,
            "kernel/lib/kshell/README.md": NOTHING,
            "kernel/mm/vmo.cpp": BOOT,
            "system/lib/concurrent": BOOT,
            "BUILD.gn": BOOT,
            "build/toolchain/x.gni": BOOT,
            "something/nobody/has/heard/of": BOOT,
            "tools/ours/perf/ab.py": TOOLS,
            "tools/ours/check/run.py": TOOLS,
            "tools/ours/ci.py": TOOLS,
            "tools/ours/ticket/store.py": TOOLS,
            ".github/workflows/ci.yaml": TOOLS,
            ".githooks/pre-commit": TOOLS,
            "tools/ours/test/run.py": EVERYTHING,
            "tools/ours/emu/qemu.py": EVERYTHING,
            "tools/ours/cli.py": EVERYTHING,
            "ours": EVERYTHING,
            "build/profiles.json": EVERYTHING,
            "build/test_scopes.json": EVERYTHING,
        }.items():
            with self.subTest(path=path):
                self.assertEqual(plan.needs(path), needs)


@unittest.skipUnless(plan.compiler(), "no prebuilt clang")
class CommentOnly(unittest.TestCase):
    def test_what_counts_as_the_same_code(self):
        same = [("int a; // one\n", "int a; // two\n"),
                ("int a;\n", "/* about a */\nint a;\n"),
                ("int a; // gone\nint b;\n", "int a;\nint b;\n"),
                ('char const *s = "//x";\n', '// s\nchar const *s = "//x";\n')]
        different = [("int a = 1;\n", "int a = 2;\n"),
                     ('char const *s = "//x";\n', 'char const *s = "//y";\n'),
                     ("#define F(x) x\n", "#define F (x) x\n"),
                     ("#define A\nint x;\n", "#define A int x;\n"),
                     ("int a;\n", "// int a;\n")]
        for old, new in same:
            with self.subTest(old=old, new=new):
                self.assertTrue(plan.same_code(old, new))
        for old, new in different:
            with self.subTest(old=old, new=new):
                self.assertFalse(plan.same_code(old, new))


class Changes(Repository):
    def test_every_way_a_file_can_differ_is_seen(self):
        self.write("kernel/a.cpp", "int a = 2;\n")
        self.write("kernel/new.cpp", "int n;\n")
        self.write("out/ignored", "")
        self.git("mv", "docs/x.md", "docs/y.md")
        (self.root / "tools/ours/perf/p.py").unlink()
        self.assertEqual(plan.changed_files(self.root),
                         ["docs/x.md", "docs/y.md", "kernel/a.cpp", "kernel/new.cpp",
                          "tools/ours/perf/p.py"])

    def test_commits_since_a_base_count(self):
        self.write("kernel/a.cpp", "int a = 2;\n")
        self.git("commit", "-qam", "second")
        self.assertEqual(plan.changed_files(self.root), [])
        self.assertEqual(plan.changed_files(self.root, "HEAD~1"), ["kernel/a.cpp"])

    def test_the_plan_is_the_union_of_what_the_files_need(self):
        self.write("docs/x.md", "# y\n")
        self.assertEqual(plan.make(self.root, plan.changed_files(self.root)), NOTHING)
        self.write("tools/ours/perf/p.py", "x = 2\n")
        self.assertEqual(plan.make(self.root, plan.changed_files(self.root)), TOOLS)
        self.write("kernel/a.cpp", "int a = 2;\n")
        self.assertEqual(plan.make(self.root, plan.changed_files(self.root)), EVERYTHING)

    @unittest.skipUnless(plan.compiler(), "no prebuilt clang")
    def test_a_comment_needs_no_boot(self):
        self.write("kernel/a.cpp", "// the first\nint a = 1;\n")
        self.assertEqual(plan.make(self.root, ["kernel/a.cpp"]), NOTHING)

    @unittest.skipUnless(plan.compiler(), "no prebuilt clang")
    def test_code_that_is_only_staged_needs_a_boot(self):
        self.write("kernel/a.cpp", "int a = 2;\n")
        self.git("add", "kernel/a.cpp")
        self.write("kernel/a.cpp", "// back\nint a = 1;\n")
        self.assertEqual(plan.make(self.root, ["kernel/a.cpp"]), BOOT)

    def test_a_deleted_source_needs_a_boot(self):
        (self.root / "kernel/a.cpp").unlink()
        self.assertEqual(plan.make(self.root, plan.changed_files(self.root)), BOOT)


class Ledger(Repository):
    out = property(lambda self: self.root / "out/bringup.x86")

    def key(self) -> str:
        return ledger.key(ledger.digest(self.root), self.root, self.out, os.environ)

    def test_documents_do_not_change_the_key_and_code_does(self):
        first = self.key()
        self.write("docs/x.md", "# changed\n")
        self.assertEqual(self.key(), first)
        self.write("kernel/a.cpp", "int a = 2;\n")
        self.assertNotEqual(self.key(), first)
        self.write("kernel/a.cpp", "int a = 1;\n")
        self.assertEqual(self.key(), first)
        self.write("kernel/new.cpp", "")
        self.assertNotEqual(self.key(), first)

    def test_a_submodule_directory_git_does_not_look_into_counts(self):
        head = self.git("rev-parse", "HEAD").strip()
        self.git("update-index", "--add", "--cacheinfo", f"160000,{head},vendor/lib")
        self.write("vendor/lib/x.c", "int x;\n")
        first = self.key()
        self.write("vendor/lib/x.c", "int y;\n")
        self.assertNotEqual(self.key(), first)

    def test_the_machine_and_the_build_arguments_are_part_of_the_key(self):
        first = self.key()
        with mock.patch.dict(os.environ, {"SMP": "1"}):
            self.assertNotEqual(self.key(), first)
        self.write("out/bringup.x86/args.gn", "other = true\n")
        self.assertNotEqual(self.key(), first)

    def test_two_checkouts_of_the_same_content_share_a_key(self):
        keys = []
        for root in (self.root, self.root.parent / "other"):
            out = root / "out/bringup.x86"
            out.mkdir(parents=True, exist_ok=True)
            (out / "args.gn").write_text(f'clang_tool_dir = "{root}/prebuilt/clang/llvm-23/bin"\n')
            keys.append(ledger.key("content", root, out, {}))
        self.assertEqual(keys[0], keys[1])

    def test_nothing_is_keyed_that_cannot_be_known(self):
        with mock.patch.dict(os.environ, {"DISK": "/x.img"}):
            self.assertIsNone(self.key())
        (self.out / "args.gn").unlink()
        self.assertIsNone(self.key())

    def test_plan_coverage_respects_mode_and_suites(self):
        ledger.record_plan("k", "none", (), self.root)
        self.assertIsNotNone(ledger.covered_plan("k", "none", ()))
        self.assertIsNone(ledger.covered_plan("k", "suites", ("Port",)))
        self.assertIsNone(ledger.covered_plan("k", "all", ()))

        ledger.record_plan("k", "suites", ("Port", "VmoZero"), self.root)
        self.assertIsNotNone(ledger.covered_plan("k", "none", ()))
        self.assertIsNotNone(ledger.covered_plan("k", "suites", ("Port",)))
        self.assertIsNotNone(ledger.covered_plan("k", "suites", ("Port", "VmoZero")))
        self.assertIsNone(ledger.covered_plan("k", "suites", ("Port", "Steal")))
        self.assertIsNone(ledger.covered_plan("k", "all", ()))

        ledger.record_plan("k", "suites", ("Steal",), self.root)
        self.assertIsNotNone(ledger.covered_plan("k", "suites", ("Port", "Steal")))

        ledger.record_plan("k", "all", (), self.root)
        self.assertIsNotNone(ledger.covered_plan("k", "all", ()))
        self.assertIsNotNone(ledger.covered_plan("k", "suites", ("Anything",)))
        ledger.record_plan("k", "none", (), self.root)  # weaker does not overwrite
        self.assertIsNotNone(ledger.covered_plan("k", "all", ()))


class Commands(Repository):
    """commit.main() with what it runs replaced by a recorder."""

    def setUp(self):
        super().setUp()
        self.ran: list[list[str]] = []
        self.failing: str | None = None
        self.during = lambda: None

    def runner(self, command: list[str]) -> int:
        words = command[2:] if command[1].endswith("cli.py") else command[1:]
        self.ran.append(words)
        self.during()
        return int(words[0] == self.failing)

    def commit(self, *arguments: str) -> tuple[int, str]:
        self.ran = []
        with contextlib.redirect_stdout(io.StringIO()) as output, \
                contextlib.redirect_stderr(output):
            try:
                status = commit.main(list(arguments), root=self.root, run=self.runner)
            except SystemExit as stop:
                status = stop.code
        return status, output.getvalue()


class Commit(Commands):
    def names(self) -> list[str]:
        return [words[0] for words in self.ran]

    def invoked_test(self) -> list[str]:
        return next(words for words in self.ran if words[0] == "test")

    def ktests(self) -> list[str]:
        words = self.invoked_test()
        return [words[i + 1] for i, word in enumerate(words) if word == "--ktest"]

    def test_documents_are_checked_and_nothing_is_booted(self):
        self.write("docs/x.md", "# y\n")
        self.assertEqual(self.commit()[0], 0)
        self.assertEqual(self.names(), ["check", "-m"])
        self.assertIn("test_layout.py", self.ran[-1])  # it reads documents

    def test_tool_tests_are_not_repeated_over_the_same_tree(self):
        self.write("tools/ours/perf/p.py", "x = 2\n")
        for expected in (["check", "-m"], ["check"]):
            self.assertEqual(self.commit()[0], 0)
            self.assertEqual(self.names(), expected)
        self.write("docs/x.md", "# a document a tool test may read\n")
        self.commit()
        self.assertEqual(self.names(), ["check", "-m"])

    def test_userspace_change_runs_no_ktest(self):
        self.write("system/driver/kbd.cpp", "int k = 2;\n")
        self.assertEqual(self.commit()[0], 0)
        self.assertEqual(self.names(), ["check", "-m", "test"])
        self.assertIn("--no-ktest", self.invoked_test())
        self.assertEqual(self.ktests(), [])

    def test_kernel_module_change_runs_only_its_suites(self):
        self.write("kernel/mm/pmm.cpp", "int p = 2;\n")
        self.assertEqual(self.commit()[0], 0)
        self.assertEqual(self.names(), ["check", "-m", "test"])
        self.assertEqual(self.ktests(), ["PageQueues", "VmoZero"])

    def test_foundational_kernel_change_runs_smoke(self):
        self.write("kernel/a.cpp", "int a = 2;\n")
        self.assertEqual(self.commit()[0], 0)
        self.assertEqual(self.names(), ["check", "-m", "test"])
        self.assertEqual(self.ktests(), ["Ktest", "Port"])

    def test_a_changed_test_runs_only_its_own_suite(self):
        self.write("kernel/tests/slow_test.cpp", "KTEST(Slow, One) { work(); }\n")
        self.commit()
        self.assertEqual(self.ktests(), ["Slow"])
        self.assertIn("--only", self.invoked_test())
        self.assertIn("--no-host-tests", self.invoked_test())
        self.assertTrue(any("test_scopes.py" in words for words in self.ran))

    def test_module_fast_tier_vs_base_integration_tier(self):
        self.write("build/test_scopes.json", json.dumps({
            "smoke": ["Ktest", "Port"],
            "userspace_only_paths": ["system/driver/"],
            "host_only_paths": ["tests/"],
            "modules": [
                {"name": "pmm", "paths": ["kernel/mm/pmm.cpp"],
                 "suites": ["PageQueues"], "host_prefixes": ["//kernel/mm/"]},
            ],
            "scopes": [
                {"name": "mm", "paths": ["kernel/mm/"], "suites": ["PageQueues", "VmoZero"]},
            ],
        }))
        self.git("add", "build/test_scopes.json")
        self.git("commit", "-qm", "add modules")
        self.write("kernel/mm/pmm.cpp", "int p = 2;\n")
        self.assertEqual(self.commit()[0], 0)
        inv = self.invoked_test()
        self.assertEqual(self.ktests(), ["PageQueues"])
        self.assertEqual(inv[inv.index("--only") + 1], "dbg")
        self.assertIn("//kernel/mm/", inv)

        # Batch/integration mode (--base != HEAD) widens to full subsystem + both boots + all host.
        self.git("add", "kernel/mm/pmm.cpp")
        self.git("commit", "-qm", "change pmm")
        self.assertEqual(self.commit("--base", "HEAD~1")[0], 0)
        inv2 = self.invoked_test()
        self.assertEqual(self.ktests(), ["PageQueues", "VmoZero"])
        self.assertNotIn("--only", inv2)
        self.assertNotIn("--host-prefix", inv2)

    def test_host_only_edit_runs_no_qemu_boots(self):
        self.write("kernel/mm/tests/buddy_test.cpp", "int main() { return 0; }\n")
        self.assertEqual(self.commit()[0], 0)
        inv = self.invoked_test()
        self.assertIn("--no-boot", inv)
        self.assertIn("--no-ktest", inv)
        self.assertIn("//kernel/mm/", inv)

    def test_full_runs_everything_with_nothing_changed(self):
        self.assertEqual(self.commit("--full")[0], 0)
        self.assertEqual(self.names(), ["-m", "test"])
        self.assertIn("--all", self.invoked_test())
        tree_oid = self.git("rev-parse", "HEAD^{tree}").strip()
        self.assertIsNotNone(ledger.tree_covered(tree_oid, "all"))
        self.assertIsNotNone(ledger.tree_tools_passed(tree_oid))

    def test_base_integration_records_tree_oid_in_ledger(self):
        self.write("kernel/mm/pmm.cpp", "int p = 2;\n")
        self.git("add", "kernel/mm/pmm.cpp")
        self.git("commit", "-qm", "change pmm")
        self.assertEqual(self.commit("--base", "HEAD~1")[0], 0)
        tree_oid = self.git("rev-parse", "HEAD^{tree}").strip()
        self.assertIsNotNone(ledger.tree_covered(tree_oid, "suites", ("PageQueues", "VmoZero")))
        self.assertIsNone(ledger.tree_covered(tree_oid, "all"))

    def test_nothing_changed_runs_nothing(self):
        status, output = self.commit()
        self.assertEqual((status, self.ran), (0, []))
        self.assertIn("nothing changed", output)

    def test_content_already_passed_is_not_run_again(self):
        self.write("kernel/mm/pmm.cpp", "int p = 2;\n")
        key = ledger.key(ledger.digest(self.root), self.root, self.root / "out/bringup.x86", os.environ)
        ledger.record_plan(key, "suites", ("PageQueues", "VmoZero"), self.root)
        status, output = self.commit()
        self.assertEqual((status, self.names()), (0, ["check", "-m"]))
        self.assertIn("passed", output)
        self.commit("--force")
        self.assertEqual(self.names(), ["check", "-m", "test"])
        self.assertIn("--force", self.invoked_test())
        self.commit("--full")  # scoped pass does not cover --full
        self.assertEqual(self.names(), ["check", "-m", "test"])
        self.assertIn("--all", self.invoked_test())

    def test_plan_runs_nothing(self):
        self.write("kernel/a.cpp", "int a = 2;\n")
        status, output = self.commit("--plan")
        self.assertEqual((status, self.ran), (0, []))
        self.assertIn("boot", output)

    def test_it_commits_the_named_paths_once_everything_passed(self):
        self.write("kernel/a.cpp", "int a = 2;\n")
        self.write("docs/x.md", "# not named\n")
        status, output = self.commit("-m", "feat: a", "-m", "body", "kernel/a.cpp")
        self.assertEqual(status, 0, output)
        self.assertEqual(self.git("log", "-1", "--format=%B").strip(), "feat: a\n\nbody")
        self.assertEqual(self.git("show", "--name-only", "--format=").split(), ["kernel/a.cpp"])
        self.assertIn("docs/x.md", output)  # said to be left out

    def test_what_a_git_hook_says_is_passed_on(self):
        hook = self.root / ".git/hooks/post-commit"
        hook.parent.mkdir(exist_ok=True)
        hook.write_text("#!/bin/sh\necho T-0001 done >&2\n")
        hook.chmod(0o755)
        self.write("kernel/a.cpp", "int a = 2;\n")
        status, output = self.commit("-m", "feat: a", "kernel/a.cpp")
        self.assertEqual(status, 0, output)
        self.assertIn("T-0001 done", output)

    def test_a_failure_commits_nothing(self):
        self.write("kernel/a.cpp", "int a = 2;\n")
        for self.failing in ("check", "test"):
            with self.subTest(failing=self.failing):
                status, _ = self.commit("-m", "x", "kernel/a.cpp")
                self.assertEqual(status, 1)
                self.assertEqual(self.git("log", "--format=%s").split(), ["first"])
        self.assertEqual(self.git("diff", "--cached", "--name-only"), "")

    def test_a_tree_edited_under_the_tests_is_not_committed(self):
        self.write("kernel/a.cpp", "int a = 2;\n")
        self.during = lambda: self.write("kernel/a.cpp", "int a = 3;\n")
        status, output = self.commit("-m", "x", "kernel/a.cpp")
        self.assertEqual(status, 1)
        self.assertIn("changed while", output)
        self.assertEqual(self.git("log", "--format=%s").split(), ["first"])

    def test_paths_are_read_from_the_directory_it_is_run_in(self):
        self.write("kernel/a.cpp", "int a = 2;\n")
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(self.root / "kernel")
        status, output = self.commit("-m", "x", "a.cpp")
        self.assertEqual(status, 0, output)
        self.assertEqual(self.git("show", "--name-only", "--format=").split(), ["kernel/a.cpp"])

    def test_nothing_to_commit_is_said_before_anything_runs(self):
        self.write("kernel/a.cpp", "int a = 2;\n")
        status, output = self.commit("-m", "x")
        self.assertNotEqual(status, 0)
        self.assertEqual(self.ran, [])
        self.assertIn("nothing is staged", output)


class Recorded(Commands):
    """Which stages a commit says are to come (common/jobs.py). What it runs is a
    stand-in here, so only its own stages are begun."""

    def stages(self, *arguments: str) -> dict[str, str]:
        with tempfile.TemporaryDirectory() as gate, \
                mock.patch.dict(os.environ, {"OURS_GATE_DIR": gate, "OURS_GATE": "1", "CI": "",
                                             jobs.VARIABLE: ""}):
            with jobs.command("commit") as job:
                job.status, _ = self.commit(*arguments)
            (job,) = jobs.every()
        self.listed = [stage["name"] for stage in job["stages"]]
        return {stage["name"]: stage["state"] for stage in job["stages"]}

    def test_documents(self):
        self.write("docs/x.md", "# y\n")
        self.assertEqual(self.stages(), {"lint": "unreached", "tool-tests": "passed"})

    def test_kernel_code_is_all_planned_before_anything_runs(self):
        self.write("kernel/mm/pmm.cpp", "int p = 2;\n")
        stages = self.stages("-m", "x", "kernel/mm/pmm.cpp")
        self.assertEqual(self.listed, [
            "lint", "build", "tidy", "tool-tests", "build", "host-tests", "boot-dbg", "boot-rel",
            "ktest", "debugger", "commit"])
        self.assertEqual((stages["tool-tests"], stages["commit"]), ("passed", "passed"))

    def test_a_program_plans_no_kernel_tests(self):
        self.write("system/driver/kbd.cpp", "int k = 2;\n")
        self.assertNotIn("ktest", self.stages())

    def test_what_passed_before_is_skipped(self):
        self.write("tools/ours/perf/p.py", "x = 2\n")
        self.assertEqual(self.stages()["tool-tests"], "passed")
        self.assertEqual(self.stages()["tool-tests"], "skipped")
        self.write("system/driver/kbd.cpp", "int k = 2;\n")
        key = ledger.key(ledger.digest(self.root), self.root, self.root / "out/bringup.x86", os.environ)
        ledger.record_plan(key, "none", (), self.root)
        stages = self.stages()
        self.assertEqual((stages["boot-dbg"], stages["host-tests"]), ("skipped", "skipped"))

    def test_the_tools_tests_do_not_write_into_the_commits_job(self):
        self.write("tools/ours/perf/p.py", "x = 2\n")
        seen = []
        self.during = lambda: seen.append(bool(os.environ.get(jobs.VARIABLE)))
        self.stages()
        self.assertEqual(seen, [True, False])  # check, then the unit tests

    def test_a_deleted_source_is_linted_and_not_built_for_tidy(self):
        (self.root / "kernel/a.cpp").unlink()
        self.assertIn("lint", self.stages())
        self.assertEqual(self.listed.count("build"), 1)


class Recording(Repository):
    """A whole `./ours test` that passes is remembered."""

    def test(self, *arguments: str, status: int = 0, during=lambda: None) -> None:
        def run(root, out, args) -> int:
            during()
            return status

        with mock.patch.object(test_run, "repo_root", return_value=self.root), \
                mock.patch.object(test_run, "run_check", run), \
                mock.patch.object(test_run, "run_named", run), \
                contextlib.redirect_stdout(io.StringIO()):
            test_run.main(list(arguments))

    def passed(self, mode: str = "all", suites: tuple[str, ...] = ()) -> bool:
        key = ledger.key(ledger.digest(self.root), self.root, self.root / "out/bringup.x86", os.environ)
        return ledger.covered_plan(key, mode, suites) is not None

    def test_only_a_whole_passing_run_over_unchanged_content(self):
        for arguments in (["Slow.One"], ["--only", "dbg"], ["--no-tests"], ["--no-host-tests"],
                          ["--no-build"]):
            self.test(*arguments)
        self.test(status=1)
        self.test(during=lambda: self.write("kernel/a.cpp", "int a = 3;\n"))
        self.write("kernel/a.cpp", "int a = 1;\n")
        self.assertFalse(self.passed("none"))
        self.test("--no-ktest")
        self.assertTrue(self.passed("none"))
        self.assertFalse(self.passed("suites", ("Port",)))
        self.test("--ktest", "Port")
        self.assertTrue(self.passed("suites", ("Port",)))
        self.assertFalse(self.passed("all"))
        self.test("--all")
        self.assertTrue(self.passed("all"))


if __name__ == "__main__":
    unittest.main()
