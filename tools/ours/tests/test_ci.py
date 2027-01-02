"""Tests of `./ours ci` on throwaway git repositories and build directories."""
import contextlib
import io
import json
import os
import subprocess
import re
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock


sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours import ci  # noqa: E402
from ours.build import configure  # noqa: E402
from ours.emu import qemu  # noqa: E402
from ours.common import gitdiff  # noqa: E402


def git(repo: Path, *args: str) -> str:
    env = {**gitdiff.git_env(), "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@t",
           "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@t"}
    return subprocess.run(["git", *args], cwd=repo, check=True, capture_output=True,
                          text=True, env=env).stdout.strip()


class Repo(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.repo = Path(self.temporary.name)
        git(self.repo, "init", "-q", "-b", "main")
        self.commit({"a.cpp": "int a;\n", "README.md": "# a\n"})
        self.first = git(self.repo, "rev-parse", "HEAD")

    def tearDown(self):
        self.temporary.cleanup()

    def commit(self, files):
        for name, text in files.items():
            path = self.repo / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", "x")


class BaseTest(Repo):
    def test_changed_paths_from_the_merge_base(self):
        git(self.repo, "checkout", "-q", "-b", "topic")
        self.commit({"b.gn": "group(\"b\") {}\n", "a.cpp": "int a = 1;\n"})
        git(self.repo, "checkout", "-q", "main")
        self.commit({"main-only.md": "# m\n"})
        git(self.repo, "checkout", "-q", "topic")
        start = ci.merge_base("main", cwd=self.repo)
        self.assertEqual(start, self.first)
        self.assertEqual(ci.changed_paths(start, cwd=self.repo), ["a.cpp", "b.gn"])

    def first_push(self, pushed=None):
        env = {"GITHUB_REF_NAME": pushed} if pushed else {}
        with mock.patch.object(ci, "FIRST_PUSH_CANDIDATES", ("refs/heads/main", "refs/heads/baseline/")), \
                mock.patch.object(ci, "PUSHED_BRANCH", "refs/heads/{}"), \
                mock.patch.dict(os.environ, env, clear=False):
            if not pushed:
                os.environ.pop("GITHUB_REF_NAME", None)
            return ci.merge_base(ci.NO_COMMIT, cwd=self.repo), ci.merge_base("", cwd=self.repo)

    def test_a_first_push_off_main_compares_with_main(self):
        git(self.repo, "checkout", "-q", "-b", "topic")
        self.commit({"c.cpp": "int c;\n"})
        self.assertEqual(self.first_push(), (self.first, self.first))

    def test_a_first_push_off_a_diverged_baseline_compares_with_the_baseline(self):
        git(self.repo, "checkout", "-q", "-b", "baseline/1")
        for n in range(3):
            self.commit({f"base{n}.md": "# b\n"})
        fork = git(self.repo, "rev-parse", "HEAD")
        git(self.repo, "checkout", "-q", "main")
        self.commit({"main-only.md": "# m\n"})
        git(self.repo, "checkout", "-q", "-b", "topic", "baseline/1")
        self.commit({"c.cpp": "int c;\n"})
        self.assertEqual(self.first_push(), (fork, fork))
        self.assertEqual(ci.changed_paths(fork, cwd=self.repo), ["c.cpp"])

    def test_the_pushed_branch_is_never_its_own_base(self):
        git(self.repo, "checkout", "-q", "-b", "baseline/2")
        self.commit({"c.cpp": "int c;\n"})
        # Unexcluded, baseline/2 is HEAD and the push would be judged on nothing.
        self.assertEqual(self.first_push(pushed="baseline/2"), (self.first, self.first))

    def test_manual_dispatch_on_only_candidate_branch_falls_back_to_parent(self):
        self.commit({"c.cpp": "int c;\n"})
        self.assertEqual(self.first_push(pushed="main"), (self.first, self.first))

    def test_an_unknown_base_is_an_error(self):
        with self.assertRaises(ci.CiError):
            ci.merge_base("no-such-branch", cwd=self.repo)

    def test_the_checkers_diff_against_the_base_they_are_given(self):
        self.commit({"a.cpp": "int a;\nint b;\n"})
        with mock.patch.dict(os.environ, {gitdiff.BASE_VARIABLE: self.first}):
            diff = gitdiff.repo_diff(self.repo)
        self.assertEqual(gitdiff.added_lines(diff, "a.cpp"), {2})
        with mock.patch.dict(os.environ, {gitdiff.BASE_VARIABLE: ""}):
            self.assertEqual(gitdiff.repo_diff(self.repo), "")


class CheckTest(Repo):
    def test_each_checker_gets_its_files_and_the_base(self):
        paths = ["w.py", "x.hpp", "y.gni", "z.md"]
        calls = []

        def run_step(name, command, env=None):
            calls.append((name, command, (env or {}).get(gitdiff.BASE_VARIABLE)))
            return True

        with mock.patch.object(ci, "ROOT", self.repo), \
                mock.patch.object(ci, "merge_base", lambda base: self.first), \
                mock.patch.object(ci, "changed_paths", lambda base: paths), \
                mock.patch.object(ci, "run_step", run_step), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertTrue(ci.check(self.first))
        by_name = {name: (command, base) for name, command, base in calls}
        self.assertEqual(by_name["format-cpp"][0][-1], "x.hpp")
        self.assertEqual(by_name["format-gn"][0][-1], "y.gni")
        self.assertEqual(by_name["lint-docs"][0][-2:], ["--changed", "z.md"])
        self.assertEqual(by_name["format-cpp"][1], self.first)
        self.assertEqual(by_name["api-docs"][0][-3:], ["check", "api", "--check"])
        self.assertEqual(by_name["api-docs"][1], self.first)
        self.assertEqual(by_name["verify-comments"][0][-2:], ["check", "comments"])
        self.assertIn("script-tests", by_name)

    def test_verify_comments_is_skipped_when_no_cpp_changed(self):
        paths = ["z.md"]
        calls = []

        def run_step(name, command, env=None):
            calls.append(name)
            return True

        with mock.patch.object(ci, "ROOT", self.repo), \
                mock.patch.object(ci, "merge_base", lambda base: self.first), \
                mock.patch.object(ci, "changed_paths", lambda base: paths), \
                mock.patch.object(ci, "check_skill_links", lambda: []), \
                mock.patch.object(ci, "run_step", run_step), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertTrue(ci.check(self.first))
        self.assertNotIn("verify-comments", calls)

    def test_skill_links_detects_missing_and_broken_symlinks(self):
        skill = self.repo / ".agents/skills/demo"
        skill.mkdir(parents=True)
        (skill / "SKILL.md").write_text("---\nname: demo\ndescription: demo\n---\n")
        claude_skills = self.repo / ".claude/skills"
        claude_skills.mkdir(parents=True)
        self.assertTrue(any("missing symlink" in p for p in ci.check_skill_links(cwd=self.repo)))
        (claude_skills / "demo").symlink_to("../../.agents/skills/demo")
        self.assertEqual(ci.check_skill_links(cwd=self.repo), [])
        (claude_skills / "stale").symlink_to("../../.agents/skills/does-not-exist")
        self.assertTrue(any("broken symlink" in p for p in ci.check_skill_links(cwd=self.repo)))


class ArtifactsTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.base = Path(self.temporary.name)
        self.out = self.base / "out"
        self.dest = self.base / "artifacts"
        self.out.mkdir()
        (self.out / "product_info.json").write_text(json.dumps([
            {"name": "bringup", "cpu": "x86", "output_dir": ""},
            {"image": "kernel.dev", "obi": "kernel.dev.obi",
             "debug_manifest": "kernel.dev.debug.json",
             "label": "//kernel/products/image/dev:dev"},
            {"image": "kernel.dev.dbg_1", "obi": "kernel.dev.dbg_1.obi",
             "debug_manifest": "kernel.dev.dbg_1.debug.json",
             "label": "//kernel/products/image/dev.dbg_1:dev.dbg_1"},
            {"bootshim": ci.SHIM, "cpu": "x86"},
        ]))
        for name in ("dev", "dev.dbg_1"):
            (self.out / f"kernel.{name}.obi").write_bytes(b"obi " + name.encode())
            (self.out / f"kernel.{name}.debug.json").write_text(json.dumps(
                [{"debug": f"obj/{name}/vmours", "environment": "kernel"},
                 {"image": f"kernel.{name}", "obi": f"kernel.{name}.obi"}]))
            elf = self.out / "obj" / name / "vmours"
            elf.parent.mkdir(parents=True)
            elf.write_bytes(b"\x7fELF")
        shim = self.out / ci.SHIM
        shim.parent.mkdir(parents=True)
        shim.write_bytes(b"\x7fELF shim")
        self.logs = self.base / "logs"
        self.logs.mkdir()
        (self.logs / "dbg.log").write_text("boot\n")
        (self.logs / "esp.img").write_bytes(b"big")
        patch = mock.patch.object(ci, "log_directory", lambda prefix, out: self.logs)
        patch.start()
        self.addCleanup(patch.stop)

    def tearDown(self):
        self.temporary.cleanup()

    def test_collects_what_gn_names_and_the_logs(self):
        self.assertEqual(ci.collect(self.out, self.dest), [])
        files = sorted(p.relative_to(self.dest).as_posix() for p in self.dest.rglob("*") if p.is_file())
        self.assertEqual(files, ["SHA256SUMS", "bootshim", "debug/obj/dev.dbg_1/vmours", "debug/obj/dev/vmours",
                                 "kernel.dev.dbg_1.debug.json", "kernel.dev.dbg_1.obi",
                                 "kernel.dev.debug.json", "kernel.dev.obi", "logs/dbg.log"])
        sums = (self.dest / "SHA256SUMS").read_text().splitlines()
        # The top-level files a release publishes, not the logs or the ELFs.
        self.assertEqual(sorted(line.split("  ")[1] for line in sums),
                         ["bootshim", "kernel.dev.dbg_1.debug.json", "kernel.dev.dbg_1.obi",
                          "kernel.dev.debug.json", "kernel.dev.obi"])

    def test_a_failed_build_still_saves_the_logs(self):
        (self.out / "kernel.dev.obi").unlink()
        missing = ci.collect(self.out, self.dest)
        self.assertEqual(missing, [str(self.out / "kernel.dev.obi")])
        self.assertTrue((self.dest / "logs/dbg.log").is_file())


class VerifyTest(unittest.TestCase):
    def test_boot_check_is_told_which_kernel_tests_to_leave_out(self):
        with mock.patch.object(ci, "run_step", return_value=True) as run_step:
            self.assertTrue(ci.verify("out/x", 60))
        command = run_step.call_args.args[1]
        skipped = [command[i + 1] for i, word in enumerate(command) if word == "--ktest-skip"]
        self.assertEqual(skipped, list(ci.KTEST_SKIPPED))
        self.assertIn("Timer.OneShotLatenessIsUnderAFifthOfATick", skipped)
        self.assertIn("--all", command)


class ArchTest(unittest.TestCase):
    def verified(self, *argv):
        with mock.patch.object(ci, "run_step", return_value=True) as run_step:
            self.assertEqual(ci.main(["verify", *argv]), 0)
        command = run_step.call_args.args[1]
        return [command[command.index(flag) + 1] for flag in ("--product", "--out")]

    def test_the_target_architecture_picks_the_product_and_the_build_directory(self):
        self.assertEqual(self.verified(), ["bringup.x86", "out/ci.x86"])
        self.assertEqual(self.verified("--arch", "riscv"), ["bringup.riscv", "out/ci.riscv"])
        self.assertEqual(self.verified("--arch", "riscv", "--out", "out/y"),
                         ["bringup.riscv", "out/y"])


class WorkflowTest(unittest.TestCase):
    def test_ci_runs_a_job_per_architecture_and_release_takes_the_x86_one(self):
        workflows = Path(__file__).resolve().parents[3] / ".github/workflows"
        verify = (workflows / "ci.yaml").read_text()
        archs = re.search(r"arch: \[([\w, ]+)\]", verify).group(1).split(", ")
        self.assertIn("x86", archs)
        self.assertLessEqual(set(archs), set(configure.VALID_CPUS))
        for text in ('--arch "$ARCH"', "name: ours-${{ matrix.arch }}-${{ github.sha }}"):
            self.assertIn(text, verify)
        self.assertIn("name: ours-x86-${{ github.sha }}", (workflows / "release.yaml").read_text())

    def test_the_boots_run_on_x86_linux_with_the_packages_qemu_is_taken_from(self):
        workflows = Path(__file__).resolve().parents[3] / ".github/workflows"
        for name in ("ci.yaml", "nightly.yaml"):
            text = (workflows / name).read_text()
            self.assertEqual(re.findall(r"runs-on: (\S+)", text), ["ubuntu-24.04"], name)
            self.assertIn(f"apt-get install -y {qemu.LINUX_PACKAGES}", text, name)


class NightlyTest(unittest.TestCase):
    def nightly(self, *results):
        """The exit status of `./ours ci nightly` and each boot's flags by
        profile, with the steps answering |results| in turn."""
        with mock.patch.object(ci, "run_step", side_effect=results) as run_step:
            status = ci.main(["nightly"])
        boots = {}
        for call in run_step.call_args_list:
            command = call.args[1]
            boots[command[command.index("--profile") + 1]] = command
        return status, boots

    def test_boots_both_profiles_and_leaves_out_what_ci_leaves_out(self):
        status, boots = self.nightly(True, True)
        self.assertEqual(status, 0)
        self.assertEqual(list(boots), ["high-mem", "numa"])
        self.assertIn("--no-tests", boots["high-mem"])
        self.assertNotIn("--all", boots["high-mem"])
        self.assertNotIn("--no-tests", boots["numa"])
        self.assertIn("--all", boots["numa"])
        skipped = [boots["numa"][i + 1] for i, word in enumerate(boots["numa"])
                   if word == "--ktest-skip"]
        self.assertEqual(skipped, list(ci.KTEST_SKIPPED))

    def test_a_failed_profile_does_not_stop_the_next(self):
        status, boots = self.nightly(False, True)
        self.assertEqual(status, 1)
        self.assertEqual(list(boots), ["high-mem", "numa"])


if __name__ == "__main__":
    unittest.main()
