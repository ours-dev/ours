#!/usr/bin/env python3
"""Tests of tools/ours/check/run.py: `./ours check`."""
from __future__ import annotations

import contextlib
import io
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours.check import run as check  # noqa: E402
from ours.common import jobs  # noqa: E402


class Repository(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        patch = mock.patch.dict(os.environ, {"OURS_GATE": "0"})
        patch.start()
        self.addCleanup(patch.stop)
        os.environ.pop("OURS_DIFF_BASE", None)
        self.git("init", "-q")
        self.write("kept.cpp", "int a;\n")
        self.write("gone.cpp", "int b;\n")
        self.commit()

    def git(self, *arguments):
        subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", *arguments],
                       cwd=self.root, check=True, capture_output=True)

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def commit(self):
        self.git("add", "-A")
        self.git("commit", "-q", "-m", "c", "--no-verify")


class Changed(Repository):
    def test_staged_unstaged_and_untracked_files_are_yours_and_deleted_ones_are_not(self):
        self.write("kept.cpp", "int a;\nint c;\n")
        self.write("staged.gn", "x = 1\n")
        self.git("add", "staged.gn")
        self.write("new dir/new.md", "# t\n")
        (self.root / "gone.cpp").unlink()
        self.assertEqual(check.changed_files(self.root, "HEAD"),
                         ["kept.cpp", "new dir/new.md", "staged.gn"])

    def test_a_base_adds_what_was_committed_since(self):
        self.write("later.cpp", "int d;\n")
        self.commit()
        self.assertEqual(check.changed_files(self.root, "HEAD"), [])
        self.assertEqual(check.changed_files(self.root, "HEAD~1"), ["later.cpp"])


class TidyPlan(unittest.TestCase):
    DEPS = """obj/a.o: #deps 3, deps mtime 1 (VALID)
    ../../src/a.cpp
    ../../include/one.hpp
    ../../include/two.hpp

obj/b.o: #deps 2, deps mtime 1 (VALID)
    ../../src/b.cpp
    ../../include/two.hpp
"""

    def plan(self, *changed, compiled=("src/a.cpp", "src/b.cpp")):
        root = Path("/tree")
        units = check.parse_deps(self.DEPS, root, root / "out/x")
        return check.tidy_plan(list(changed), units, set(compiled))

    def test_the_deps_name_what_each_source_includes(self):
        units = check.parse_deps(self.DEPS, Path("/tree"), Path("/tree/out/x"))
        self.assertEqual(units, {"src/a.cpp": {"include/one.hpp", "include/two.hpp"},
                                 "src/b.cpp": {"include/two.hpp"}})

    def test_a_record_s_source_need_not_be_its_first_file(self):
        # The host compiler lists the SDK's settings file first.
        deps = ("obj/a.o: #deps 3, deps mtime 1 (VALID)\n    /sdk/SDKSettings.json\n"
                "    ../../src/a.cpp\n    ../../include/one.hpp\n")
        units = check.parse_deps(deps, Path("/tree"), Path("/tree/out/x"))
        self.assertIn("include/one.hpp", units["src/a.cpp"])
        self.assertEqual(list(units), ["src/a.cpp"])

    def test_a_source_another_source_includes_is_checked_inside_it(self):
        units = {"src/a.cpp": {"src/part.cpp"}}
        self.assertEqual(check.tidy_plan(["src/part.cpp"], units, {"src/a.cpp"}),
                         ([("src/a.cpp", ["src/part.cpp"])], []))

    def test_headers_are_checked_inside_as_few_sources_as_include_them(self):
        runs, skipped = self.plan("include/one.hpp", "include/two.hpp")
        self.assertEqual(runs, [("src/a.cpp", ["include/one.hpp", "include/two.hpp"])])
        self.assertEqual(skipped, [])

    def test_a_changed_source_is_checked_and_carries_its_changed_headers(self):
        runs, _ = self.plan("src/b.cpp", "include/two.hpp")
        self.assertEqual(runs, [("src/b.cpp", ["include/two.hpp"])])

    def test_what_this_build_does_not_compile_is_named_not_passed(self):
        runs, skipped = self.plan("src/other.cpp", "include/unused.hpp", "src/a.cpp",
                                  compiled=["src/b.cpp"])
        self.assertEqual(runs, [])
        self.assertEqual(skipped, ["src/other.cpp", "include/unused.hpp", "src/a.cpp"])


class Run(Repository):
    """check.main() with the tools replaced by a recorder."""

    def setUp(self):
        super().setUp()
        self.ran: list[list[str]] = []
        self.failing: set[str] = set()
        patches = (mock.patch.object(check, "run_tool", self.tool),
                   mock.patch.object(check, "tidy", self.tidy))
        for patch in patches:
            patch.start()
            self.addCleanup(patch.stop)
        self.tidied: list[list[str]] = []

    def tool(self, root, words, arguments):
        name = " ".join(words)
        self.ran.append([name, *arguments])
        return (1, f"{name} found something\n") if name in self.failing else (0, "")

    def tidy(self, root, out, files, ranges):
        self.tidied.append(files)
        return True, "1 files"

    def run_check(self, *arguments):
        with contextlib.redirect_stdout(io.StringIO()) as said:
            status = check.main(list(arguments), root=self.root)
        return status, said.getvalue()

    def test_nothing_changed_says_so_and_how_to_check_commits(self):
        status, said = self.run_check()
        self.assertEqual(status, 0)
        self.assertIn("--base", said)
        self.assertEqual(self.ran, [])

    def test_each_kind_of_file_gets_its_checks(self):
        self.write("kernel/x.cpp", "int x;\n")
        self.write("BUILD.gn", "\n")
        self.write("note.md", "# n\n")
        status, said = self.run_check()
        self.assertEqual(status, 0, said)
        self.assertEqual(self.ran, [
            ["check fmt cpp --check", "kernel/x.cpp"],
            ["check fmt gn --check", "BUILD.gn"],
            ["check docs --changed", "note.md"],
            ["check api --check"],
            ["check comments eyesight", "BUILD.gn", "kernel/x.cpp"],
            ["check comments"]])
        self.assertEqual(self.tidied, [["kernel/x.cpp"]])

    def test_one_failure_shows_its_output_and_does_not_hide_the_others(self):
        self.write("kernel/x.cpp", "int x;\n")
        self.failing = {"check fmt cpp --check"}
        status, said = self.run_check()
        self.assertEqual(status, 1)
        self.assertIn("check fmt cpp --check found something", said)
        self.assertRegex(said, r"format-cpp\s+FAIL")
        self.assertRegex(said, r"tidy\s+PASS")

    def test_fix_rewrites_what_can_be_rewritten(self):
        self.write("kernel/x.cpp", "int x;\n")
        self.write("BUILD.gn", "\n")
        self.run_check("--fix")
        self.assertIn(["check fmt cpp", "kernel/x.cpp"], self.ran)
        self.assertIn(["check fmt gn", "BUILD.gn"], self.ran)
        self.assertIn(["check comments eyesight", "--fix", "BUILD.gn", "kernel/x.cpp"], self.ran)

    def stages(self) -> list[tuple[str, str]]:
        """What the check says of itself, less what the stand-in for tidy()
        leaves out."""
        with tempfile.TemporaryDirectory() as gate, \
                mock.patch.dict(os.environ, {"OURS_GATE": "1", "CI": "", "OURS_GATE_DIR": gate,
                                             jobs.VARIABLE: ""}):
            with jobs.command("check") as job:
                job.status, _ = self.run_check()
            return [(s["name"], s["state"]) for job in jobs.every() for s in job["stages"]]

    def test_its_stages_are_those_the_files_call_for(self):
        self.assertEqual(self.stages(), [])
        self.write("note.md", "# n\n")
        self.assertEqual(self.stages(), [("lint", "passed")])
        self.write("kernel/x.cpp", "int x;\n")
        self.failing = {"check fmt cpp --check"}
        self.assertEqual(self.stages(), [("lint", "failed"), ("build", "unreached"),
                                         ("tidy", "unreached")])

    def test_a_change_that_only_deletes_is_linted_and_not_built(self):
        (self.root / "gone.cpp").unlink()
        self.assertEqual(self.stages(), [("lint", "passed")])
        self.assertEqual(check.stages([], ["gone.cpp"]), ["lint"])
        self.assertEqual(check.stages([], ["vendor/lib/a.cpp"]), [])

    def test_a_source_with_no_changed_line_is_not_built_for_tidy(self):
        (self.root / "kept.cpp").chmod(0o755)
        self.assertEqual(self.stages(), [("lint", "passed"), ("build", "skipped"),
                                         ("tidy", "skipped")])

    def test_a_change_that_only_deletes_still_has_its_api_documents_checked(self):
        (self.root / "gone.cpp").unlink()
        self.failing = {"check api --check"}
        status, said = self.run_check()
        self.assertEqual(status, 1)
        self.assertIn(["check api --check"], self.ran)
        self.assertRegex(said, r"api-docs\s+FAIL")

    def test_vendored_code_is_not_judged(self):
        self.write("vendor/lib/a.cpp", "int x;\n")
        status, _ = self.run_check()
        self.assertEqual((status, self.ran, self.tidied), (0, [], []))


if __name__ == "__main__":
    unittest.main()
