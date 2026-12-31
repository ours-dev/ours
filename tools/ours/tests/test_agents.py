#!/usr/bin/env python3
"""`./ours tasks` and `./ours check agents`: the catalogues of .agents/."""
from __future__ import annotations

import contextlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours import cli, tasks  # noqa: E402
from ours.check import agents  # noqa: E402
from ours.common import gitdiff  # noqa: E402

COMMANDS = [("build",), ("check",), ("check", "docs"), ("disk", "gpt")]
CATALOG = "- `./ours build`, `./ours check\n  docs` and `./ours check [--fix]`; `./ours disk gpt`.\n"


class Scratch(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)

    def write(self, path: str, text: str) -> None:
        (self.root / path).parent.mkdir(parents=True, exist_ok=True)
        (self.root / path).write_text(text)


class ToolCatalog(unittest.TestCase):
    def test_a_catalog_that_names_every_command_passes(self):
        self.assertEqual(agents.tool_problems(CATALOG, COMMANDS), [])

    def test_a_new_command_must_be_listed(self):
        found = agents.tool_problems(CATALOG, [*COMMANDS, ("tasks",)])
        self.assertEqual(len(found), 1)
        self.assertIn("./ours tasks", found[0])

    def test_a_longer_command_does_not_stand_for_its_first_word(self):
        found = agents.tool_problems(CATALOG.replace("`./ours check [--fix]`", ""), COMMANDS)
        self.assertEqual(len(found), 1)
        self.assertIn("`./ours check`", found[0])

    def test_a_removed_command_must_go(self):
        for gone in ("ktest-icount", "disk volume-group"):
            found = agents.tool_problems(f"{CATALOG}`./ours {gone}`", COMMANDS)
            self.assertEqual(len(found), 1, found)
            self.assertIn(gone, found[0])


class Commands(unittest.TestCase):
    def test_the_commands_ours_runs_itself_are_the_ones_it_parses(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), self.assertRaises(SystemExit):
            cli.parse(["--help"])
        self.assertIn("{" + ",".join(cli.OWN) + "}", out.getvalue())


class TriggerCases(Scratch):
    def problems(self, *expected: str) -> list[str]:
        self.write(".agents/evals/skill_triggers.json",
                   json.dumps([{"id": "x", "expect": list(expected), "query": "q"}]))
        return agents.eval_problems(self.root)

    def test_every_skill_the_model_can_load_has_a_case(self):
        self.write(".agents/skills/group/one/SKILL.md", "---\nname: one\n---\n")
        self.write(".agents/skills/typed/SKILL.md",
                   "---\nname: typed\ndisable-model-invocation: true\n---\n")
        self.assertEqual(self.problems("one", "none"), [])
        self.assertIn("one", self.problems("none")[0])

    def test_a_case_names_a_skill_that_exists(self):
        self.assertIn("gone", self.problems("gone")[0])


class Repository(unittest.TestCase):
    def test_the_catalogues_match_what_they_describe(self):
        self.assertEqual(agents.problems(), [])


class TaskIndex(Scratch):
    def test_a_task_is_read_from_its_documents(self):
        self.write(".agents/tasks/one/DESIGN.md",
                   "# one: what it designs\n\n**Date**: 2026-12-01\n**Status**: Accepted (D1, 2026-10-28)\n")
        self.write(".agents/tasks/one/RESULT.md", "# one: what landed\n\n**Date**: 2026-12-03\n")
        self.write(".agents/tasks/TEMPLATE.md", "# Templates\n")
        [task] = tasks.read(self.root)
        self.assertEqual((task.topic, task.date, task.status, task.title, task.documents),
                         ("one", "2026-12-03", "Accepted", "what it designs", ("DESIGN", "RESULT")))

    def test_a_task_older_than_the_template_is_still_listed(self):
        self.write(".agents/tasks/old/notes.md", "没有标题\n")
        [task] = tasks.read(self.root)
        self.assertEqual((task.topic, task.date, task.status), ("old", "-", "-"))

    def test_the_archive_is_read_only_when_asked(self):
        self.write(".agents/tasks/archive/2610/done/PLAN.md", "# done: x\n")
        self.assertEqual(tasks.read(self.root), [])
        self.assertEqual([t.path for t in tasks.read(self.root, archive=True)],
                         [".agents/tasks/archive/2610/done"])

    def test_the_newest_is_first_and_a_word_narrows_the_list(self):
        self.write(".agents/tasks/a/PLAN.md", "# a: old Lock\n\n**Date**: 2026-01-01\n")
        self.write(".agents/tasks/b/PLAN.md", "# b: new\n\n**Date**: 2026-02-01\n")
        for argv, topics in (([], ["b", "a"]), (["lock"], ["a"])):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(tasks.main(argv, root=self.root), 0)
            self.assertEqual([line.split()[2] for line in out.getvalue().splitlines()], topics)


class FinishedTasks(Scratch):
    def setUp(self):
        super().setUp()
        self.git("init", "-q")

    def git(self, *args: str) -> None:
        subprocess.run(["git", *args], cwd=self.root, check=True, capture_output=True, env=gitdiff.git_env())

    def task(self, topic: str, not_done: str = "None.", **statuses: str) -> None:
        """A task with a RESULT.md, and a document for each of |statuses|."""
        for kind, status in statuses.items():
            self.write(f".agents/tasks/{topic}/{kind}.md",
                       f"# {topic}: x\n\n**Date**: 2026-11-30\n**Status**: {status}\n\n## Design\nText.\n")
        self.write(f".agents/tasks/{topic}/RESULT.md",
                   f"# {topic}: x\n\n**Date**: 2026-12-03\n\n## Not done\n{not_done}\n")

    def report(self, *argv: str) -> tuple[str, str]:
        """What is printed about the finished tasks, and about those held back."""
        self.git("add", "-A")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(tasks.main(["--finished", *argv], root=self.root), 0)
        finished, heading, held = out.getvalue().partition("Held back")
        self.assertTrue(heading, out.getvalue())
        return finished, held

    def test_a_finished_task_gets_the_command_that_archives_it(self):
        self.write(".agents/tasks/archive/2612/other/RESULT.md", "# other: x\n")
        self.task("one", DESIGN="Implemented", PLAN="Done")
        finished, held = self.report()
        self.assertIn("  git mv .agents/tasks/one .agents/tasks/archive/2612/one\n", finished)
        self.assertNotIn("one", held)

    def test_the_command_makes_a_month_that_is_not_there_yet(self):
        # git mv does not create the directory it moves into.
        self.task("one", DESIGN="Implemented")
        self.assertIn("mkdir -p .agents/tasks/archive/2612 && git mv ", self.report()[0])

    def test_every_finished_status_counts_in_any_case(self):
        for i, status in enumerate(("Implemented", "done", "ABANDONED", "Superseded by `docs/design/x.md`")):
            self.task(f"t{i}", DESIGN=status)
        finished, held = self.report()
        for i in range(4):
            self.assertIn(f"git mv .agents/tasks/t{i} ", finished)
        self.assertIn("Superseded by `docs/design/x.md`", finished)
        self.assertNotIn("t0", held)

    def test_a_document_that_is_not_finished_holds_the_task_back_and_is_named(self):
        self.task("one", DESIGN="Accepted", PLAN="Implemented")
        self.task("two", PLAN="Proposed")
        finished, held = self.report()
        self.assertNotIn("git mv", finished)
        self.assertIn("DESIGN.md: Accepted", held)
        self.assertNotIn("PLAN.md: Implemented", held)
        self.assertIn("PLAN.md: Proposed", held)

    def test_text_after_the_status_holds_the_task_back_and_is_shown(self):
        for i, status in enumerate(("Implemented; step 3 open", "In progress (steps 1 and 2 done)",
                                    "Implemented,\nexcept step 4")):
            self.task(f"t{i}", DESIGN=status)
        finished, held = self.report()
        self.assertNotIn("git mv", finished)
        self.assertIn("Implemented; step 3 open", held)
        self.assertIn("In progress (steps 1 and 2 done)", held)
        self.assertIn("Implemented, except step 4", held)

    def test_a_document_without_a_status_holds_the_task_back(self):
        self.task("one")
        self.write(".agents/tasks/one/PLAN.md", "# one: x\n\n**Date**: 2026-12-01\n")
        finished, held = self.report()
        self.assertNotIn("git mv", finished)
        self.assertIn("PLAN.md: no status", held)

    def test_a_result_needs_no_status_but_one_that_says_paused_counts(self):
        self.task("one")
        self.task("two")
        self.write(".agents/tasks/two/RESULT.md", "# two: x\n\n**Date**: 2026-12-03\n\nStatus: **Paused / Deferred**\n")
        finished, held = self.report()
        self.assertIn("git mv .agents/tasks/one ", finished)
        self.assertIn("RESULT.md: Paused / Deferred\n", held)

    def test_a_task_that_cannot_be_moved_as_printed_is_held_back(self):
        self.write(".agents/tasks/undated/RESULT.md", "# undated: x\n")
        self.task("one", DESIGN="Implemented")
        self.write(".agents/tasks/archive/2612/one/PLAN.md", "# one: earlier\n")
        finished, held = self.report()
        self.assertNotIn("git mv", finished)
        self.assertIn("no date", held)
        self.assertIn(".agents/tasks/archive/2612/one exists", held)

    def test_a_task_without_a_result_is_not_mentioned(self):
        self.write(".agents/tasks/running/DESIGN.md",
                   "# running: x\n\n**Date**: 2026-12-01\n**Status**: Implemented\n")
        self.assertNotIn("running", "".join(self.report()))

    def test_work_listed_as_not_done_is_marked_and_does_not_hold_back(self):
        self.task("one", DESIGN="Implemented", not_done="- Step 9.")
        self.assertIn('RESULT.md: "Not done" is not None', self.report()[0])
        self.task("one", DESIGN="Implemented", not_done="\nNone.")
        self.assertNotIn("Not done", self.report()[0])

    def test_files_outside_the_task_that_cite_its_path_are_counted(self):
        self.task("one", DESIGN="Implemented")
        self.task("one-more", DESIGN="Implemented")
        self.write(".agents/tasks/one/PLAN.md", "# one: x\n\n**Status**: Done\n\nSee .agents/tasks/one/DESIGN.md.\n")
        self.write("kernel/a.cpp", "// .agents/tasks/one/DESIGN.md\n// .agents/tasks/one/PLAN.md\n")
        self.write("docs/b.md", "In .agents/tasks/one.\n")
        self.write("docs/c.md", "In .agents/tasks/one-more/ and .agents/tasks/archive/2612/one/.\n")
        finished, _ = self.report()
        self.assertRegex(finished, r"one +2026-12-03  cited by 2 files\n")
        self.assertRegex(finished, r"one-more +2026-12-03  cited by 1 file\n")

    def test_a_word_narrows_it_and_nothing_is_moved(self):
        self.task("one", DESIGN="Implemented")
        self.task("two", DESIGN="Implemented")
        finished, _ = self.report("two")
        self.assertNotIn("tasks/one", finished)
        self.assertIn("tasks/two", finished)
        self.assertTrue((self.root / ".agents/tasks/two/RESULT.md").is_file())


if __name__ == "__main__":
    unittest.main()
