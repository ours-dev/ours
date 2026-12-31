#!/usr/bin/env python3
"""The index of the task records under .agents/tasks/, newest first.

    ./ours tasks              the active tasks
    ./ours tasks sched        those with this word in the topic or title
    ./ours tasks --all        the archived ones too

A line is a task's last date, its status, its topic, the documents it has and
its title. It is read from the documents each time and stored nowhere, so it
cannot fall behind them, and no two worktrees conflict over it. `-` stands for
what a document older than .agents/tasks/TEMPLATE.md does not say.
"""
from __future__ import annotations

import argparse
import dataclasses
import re
from pathlib import Path

from ours import ROOT

TASKS = ".agents/tasks"
ARCHIVE = "archive"
# The document that says best what a task is about comes first.
ORDER = ("DESIGN", "PLAN", "RESULT", "REVIEW", "STATUS")
HEAD_LINES = 15  # the title, date and status stand at the top
TITLE = re.compile(r"^# +(.+?)\s*$", re.M)
DATE = re.compile(r"^\W*(?:Date|日期)\W+(\d{4}-\d{2}-\d{2})", re.M)
STATUS = re.compile(r"^\W*(?:Status|状态)\W+(\w+(?: \w+)?)", re.M)
UNKNOWN = "-"


@dataclasses.dataclass(frozen=True)
class Task:
    path: str
    date: str
    status: str
    title: str
    documents: tuple[str, ...]

    @property
    def topic(self) -> str:
        return Path(self.path).name

    def line(self) -> str:
        return (f"{self.date:<10}  {self.status:<14}  {self.topic:<32}  "
                f"{','.join(self.documents)}  {self.title}").rstrip()


def rank(document: Path) -> tuple[int, str]:
    name = document.stem
    return (ORDER.index(name) if name in ORDER else len(ORDER), name)


def read_task(directory: Path, root: Path) -> Task:
    documents = sorted(directory.glob("*.md"), key=rank)
    heads = ["\n".join(path.read_text(encoding="utf-8", errors="replace").splitlines()[:HEAD_LINES])
             for path in documents]

    def found(pattern: re.Pattern) -> list[str]:
        return [match.group(1) for head in heads if (match := pattern.search(head))]

    titles, statuses = found(TITLE), found(STATUS)
    return Task(path=directory.relative_to(root).as_posix(),
                date=max(found(DATE), default=UNKNOWN),
                status=statuses[0] if statuses else UNKNOWN,
                title=titles[0].removeprefix(f"{directory.name}: ") if titles else UNKNOWN,
                documents=tuple(path.stem for path in documents))


def read(root: Path, archive: bool = False) -> list[Task]:
    """The tasks under |root|, newest first and those without a date last."""
    top = root / TASKS
    directories = [path for path in top.glob("*") if path.is_dir() and path.name != ARCHIVE]
    if archive:
        directories += [path for path in (top / ARCHIVE).glob("*/*") if path.is_dir()]
    by_topic = sorted((read_task(path, root) for path in directories), key=lambda task: task.topic)
    return sorted(by_topic, key=lambda task: "" if task.date == UNKNOWN else task.date, reverse=True)


def main(argv: list[str], root: Path = ROOT) -> int:
    parser = argparse.ArgumentParser(prog="ours tasks", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("word", nargs="?", default="", help="only tasks whose topic or title has it")
    parser.add_argument("--all", action="store_true", help="the archived ones too")
    args = parser.parse_args(argv)
    for task in read(root, args.all):
        if args.word.lower() in f"{task.topic} {task.title}".lower():
            print(task.line())
    return 0
