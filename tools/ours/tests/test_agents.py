#!/usr/bin/env python3
"""`./ours tasks` and `./ours check agents`: the catalogues of .agents/."""
from __future__ import annotations

import contextlib
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from ours import cli, tasks  # noqa: E402
from ours.check import agents  # noqa: E402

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


if __name__ == "__main__":
    unittest.main()
