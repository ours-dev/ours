#!/usr/bin/env python3
"""The index of the task records under .agents/tasks/, newest first.

    ./ours tasks              the active tasks
    ./ours tasks sched        those with this word in the topic or title
    ./ours tasks --all        the archived ones too
    ./ours tasks --finished   those that could be archived, and what holds the
                              others that have a RESULT.md back

A line is a task's last date, its status, its topic, the documents it has and
its title. It is read from the documents each time and stored nowhere, so it
cannot fall behind them, and no two worktrees conflict over it. `-` stands for
what a document older than .agents/tasks/TEMPLATE.md does not say.

--finished moves nothing. It prints the command that archives each task, and
how many files outside the task cite its path, which the move would break.
"""
from __future__ import annotations

import argparse
import collections
import dataclasses
import re
import subprocess
from pathlib import Path

from ours import ROOT
from ours.check import docs
from ours.common import gitdiff

TASKS = ".agents/tasks"
ARCHIVE = "archive"
# The document that says best what a task is about comes first.
ORDER = ("DESIGN", "PLAN", "RESULT", "REVIEW", "STATUS")
HEAD_LINES = 15  # the title, date and status stand at the top
TITLE = re.compile(r"^# +(.+?)\s*$", re.M)
DATE = re.compile(r"^\W*(?:Date|日期)\W+(\d{4}-\d{2}-\d{2})", re.M)
STATUS = re.compile(r"^\W*(?:Status|状态)\W+(\w+(?: \w+)?)", re.M)
UNKNOWN = "-"
# All a document says of its status: the line, and those it is wrapped onto.
STATEMENT = re.compile(r"^\W*(?:Status|状态)\W+(\w.*(?:\n(?!\s*$|\*\*|#).+)*)", re.M)
# Text after the word may say that work is left, which only a reader can tell,
# so nothing but the path a superseded design has to name may follow it. The
# template has no Done, but documents older than it say that.
FINISHED = re.compile(r"(?:Implemented|Done|Abandoned|Superseded(?: by .+)?)\.?", re.I)
CITED = re.compile(re.escape(TASKS) + r"/([\w-]+)")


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


def head(path: Path) -> str:
    return "\n".join(path.read_text(encoding="utf-8", errors="replace").splitlines()[:HEAD_LINES])


def rank(document: Path) -> tuple[int, str]:
    name = document.stem
    return (ORDER.index(name) if name in ORDER else len(ORDER), name)


def read_task(directory: Path, root: Path) -> Task:
    documents = sorted(directory.glob("*.md"), key=rank)
    heads = [head(path) for path in documents]

    def found(pattern: re.Pattern) -> list[str]:
        return [match.group(1) for text in heads if (match := pattern.search(text))]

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


def statements(task: Task, root: Path) -> dict[str, str]:
    """What each document that has a status says of it. RESULT needs none, but
    one that says the work is paused counts."""
    found = {}
    for name in ("DESIGN", "PLAN", "RESULT"):
        if name in task.documents:
            match = STATEMENT.search(head(root / task.path / f"{name}.md"))
            if match:
                found[name] = " ".join(match.group(1).replace("**", "").split())
            elif name != "RESULT":
                found[name] = "no status"
    return found


def leaves_work(result: Path) -> bool:
    """Whether the "Not done" section of |result| says anything but None."""
    parsed = docs.parse(result.read_text(encoding="utf-8", errors="replace"))
    return any("\n".join(parsed.lines[first:last]).strip(" \n-.").lower() not in ("", "none")
               for first, last, title in docs.sections(parsed, 2) if title.lower() == "not done")


def citations(root: Path) -> dict[str, set[str]]:
    """For each topic, the tracked files outside its task that cite its path."""
    grep = subprocess.run(["git", "grep", "-Izo", "-E", re.escape(TASKS) + "/[[:alnum:]_-]+"], cwd=root,
                          capture_output=True, text=True, errors="replace", env=gitdiff.git_env())
    if grep.returncode > 1:  # 1 is no match
        raise SystemExit(f"ours tasks: git grep failed: {grep.stderr.strip()}")
    found: dict[str, set[str]] = collections.defaultdict(set)
    for line in grep.stdout.splitlines():
        path, _, cited = line.partition("\0")
        match = CITED.match(cited)
        if match and not path.startswith(f"{TASKS}/{match.group(1)}/"):
            found[match.group(1)].add(path)
    return found


def report_finished(tasks: list[Task], root: Path) -> None:
    cited = citations(root)
    finished: list[str] = []
    held: list[str] = []
    for task in tasks:
        if "RESULT" not in task.documents:
            continue
        month = f"{TASKS}/{ARCHIVE}/{task.date[2:4]}{task.date[5:7]}"
        target = f"{month}/{task.topic}"
        says = statements(task, root)
        problems = [f"{name}.md: {text}" for name, text in says.items() if not FINISHED.fullmatch(text)]
        if task.date == UNKNOWN:
            problems.append("no date, so no month to archive it under")
        elif (root / target).exists():
            problems.append(f"{target} exists")
        if problems:
            held.append("\n      ".join([f"  {task.topic:<32}  {task.date}", *problems]))
            continue
        count = len(cited.get(task.topic, ()))
        lines = [f"  {task.topic:<32}  {task.date}  cited by {count} file{'' if count == 1 else 's'}"]
        lines += [f"{name}.md: {text}" for name, text in says.items() if " " in text]
        if leaves_work(root / task.path / "RESULT.md"):
            lines.append('RESULT.md: "Not done" is not None')
        # git mv does not create the directory it moves into.
        make = "" if (root / month).is_dir() else f"mkdir -p {month} && "
        finished.append("\n      ".join(lines) + f"\n  {make}git mv {task.path} {target}")
    print(f"Finished: {len(finished)}. Moving one breaks the files outside it that cite its path.")
    print("\n".join(finished))
    print(f"\nHeld back: {len(held)}. They have a RESULT.md; correct what is named here first.")
    print("\n".join(held))


def main(argv: list[str], root: Path = ROOT) -> int:
    parser = argparse.ArgumentParser(prog="ours tasks", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("word", nargs="?", default="", help="only tasks whose topic or title has it")
    which = parser.add_mutually_exclusive_group()
    which.add_argument("--all", action="store_true", help="the archived ones too")
    which.add_argument("--finished", action="store_true", help="which could be archived; moves nothing")
    args = parser.parse_args(argv)
    wanted = [task for task in read(root, args.all)
              if args.word.lower() in f"{task.topic} {task.title}".lower()]
    if args.finished:
        report_finished(wanted, root)
        return 0
    for task in wanted:
        print(task.line())
    return 0
