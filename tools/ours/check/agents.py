#!/usr/bin/env python3
"""Hold the hand-written catalogues of .agents/ to what they describe.

    ./ours check agents

.agents/TOOLS.md must name every ./ours command and none that is gone, and
.agents/evals/skill_triggers.json must have a case for every skill the model
can load and none for a skill that is gone. What a command does is still for a
person to write; that one is missing is not left to memory.

.githooks/pre-commit runs this when a commit touches either side, and
tools/ours/tests/test_agents.py runs it under `./ours commit` and CI.
"""
from __future__ import annotations

import argparse
import json
import re
from pathlib import Path

from ours import ROOT, cli

TOOLS = ".agents/TOOLS.md"
CASES = ".agents/evals/skill_triggers.json"
SKILLS = ".agents/skills"
NO_SKILL = "none"  # what a case expects when nothing should load
MENTION = re.compile(r"\./ours((?:\s+[a-z][a-z0-9-]*)+)")
NOT_LOADED_BY_THE_MODEL = re.compile(r"^disable-model-invocation:\s*true\s*$", re.M)


def tool_problems(catalog: str, commands: list[tuple[str, ...]]) -> list[str]:
    """What |catalog| leaves out of |commands|, and what it names beyond them."""
    longest_first = sorted(commands, key=len, reverse=True)
    groups = {words[0] for words in commands if len(words) > 1} - {words[0] for words in commands if len(words) == 1}
    named: set[tuple[str, ...]] = set()
    gone: set[str] = set()
    for match in MENTION.finditer(catalog):
        words = tuple(match.group(1).split())
        command = next((c for c in longest_first if words[:len(c)] == c), None)
        if command:
            named.add(command)
        else:
            gone.add(" ".join(words[:2] if words[0] in groups else words[:1]))
    return ([f"{TOOLS}: does not name `./ours {' '.join(c)}`" for c in commands if c not in named]
            + [f"{TOOLS}: names `./ours {name}`, which is not a command" for name in sorted(gone)])


def eval_problems(root: Path) -> list[str]:
    skills = {path.parent.name: path.read_text(encoding="utf-8")
              for path in (root / SKILLS).rglob("SKILL.md")}
    cases = json.loads((root / CASES).read_text(encoding="utf-8"))
    expected = {name for case in cases for name in case["expect"]} - {NO_SKILL}
    loadable = {name for name, text in skills.items()
                if not NOT_LOADED_BY_THE_MODEL.search(text.split("\n---", 1)[0])}
    return ([f"{CASES}: no case expects the skill {name}" for name in sorted(loadable - expected)]
            + [f"{CASES}: a case expects {name}, which is not a skill" for name in sorted(expected - set(skills))])


def problems(root: Path = ROOT) -> list[str]:
    return [*tool_problems((root / TOOLS).read_text(encoding="utf-8"), cli.command_names()),
            *eval_problems(root)]


def main(argv: list[str]) -> int:
    argparse.ArgumentParser(prog="ours check agents", description=__doc__,
                            formatter_class=argparse.RawDescriptionHelpFormatter).parse_args(argv)
    found = problems()
    for problem in found:
        print(problem)
    return 1 if found else 0
