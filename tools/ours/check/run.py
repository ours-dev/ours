#!/usr/bin/env python3
"""The checks of the files you changed, in one command.

    ./ours check              what differs from HEAD, new files included
    ./ours check --base REV   and what was committed since REV
    ./ours check --fix        rewrite what a tool can rewrite, report the rest

format-cpp, format-gn and lint-docs are CI's (`./ours ci`) and judge the
lines you changed. api-docs compares the docs/api document of each header you
changed or deleted with what `./ours docs` generates. comments judges the files
you touched. tidy runs clang-tidy on the C++ lines you changed, with the flags
of the build in --out, which it brings up to date first: a header is checked
inside a source that includes it. A file that build does not compile cannot be
checked and is named. --fix rewrites layout and known comment lines; documents
and clang-tidy findings are yours to fix.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

from ours import ROOT, command
import argparse
import concurrent.futures
import json
import os
import re
import subprocess
from collections.abc import Iterable
from pathlib import Path

from ours import ci
from ours.common import gitdiff, host_gate, jobs

DEFAULT_OUT = "out/bringup.x86"
# Code this repository did not write is not held to its rules.
NOT_JUDGED = ("vendor/", "prebuilt/", "third_party/")
UNITS = (".c", ".cc", ".cpp", ".cxx")
HEADERS = (".h", ".hh", ".hpp", ".hxx")
DIAGNOSTIC = re.compile(r": (?:error|warning): ")


def git_listing(root: Path, *arguments: str) -> list[str]:
    done = subprocess.run(["git", *arguments], cwd=root, capture_output=True, text=True,
                          check=True, env=gitdiff.git_env())
    return [name for name in done.stdout.split("\0") if name]


def untracked(root: Path) -> list[str]:
    return git_listing(root, "ls-files", "-z", "--others", "--exclude-standard")


def changed_files(root: Path, base: str) -> list[str]:
    """Files of the working tree that differ from |base|, and the new ones."""
    names = git_listing(root, "diff", "-z", "--name-only", "--diff-filter=ACMR", base)
    return sorted({name for name in names + untracked(root) if (root / name).is_file()})


def stages(files: list[str], deleted: Iterable[str] = ()) -> list[str]:
    """The stages (common/jobs.py) of a check of |files|, and of the documents
    that those |deleted| leave behind."""
    judged = [path for path in files if not path.startswith(NOT_JUDGED)]
    return ["lint"] * (bool(judged) or any(not path.startswith(NOT_JUDGED) for path in deleted)) \
        + ["build", "tidy"] * any(path.endswith(UNITS + HEADERS) for path in judged)


def deleted_files(root: Path, base: str) -> list[str]:
    return git_listing(root, "diff", "-z", "--name-only", "--no-renames", "--diff-filter=D", base)


def relative(path: str, directory: Path, root: Path) -> str:
    return os.path.relpath(os.path.normpath(os.path.join(directory, path)), root)


def parse_deps(text: str, root: Path, out: Path) -> dict[str, set[str]]:
    """What each source includes, from `ninja -t deps`. A record's source is
    the first of its files that is one: the host compiler lists the SDK's
    settings before it."""
    units: dict[str, set[str]] = {}

    def record(files: list[str]) -> None:
        source = next((name for name in files if name.endswith(UNITS)), None)
        if source is not None:
            units.setdefault(source, set()).update(name for name in files if name != source)

    files: list[str] = []
    for line in text.splitlines():
        if line.startswith("    "):
            files.append(relative(line.strip(), out, root))
        else:
            record(files)
            files = []
    record(files)
    return units


def tidy_plan(files: list[str], units: dict[str, set[str]],
              compiled: set[str]) -> tuple[list[tuple[str, list[str]]], list[str]]:
    """The clang-tidy runs that cover |files|, each a source and the changed
    files it includes to report from it, and the files no run can cover."""
    runs: dict[str, list[str]] = {name: [] for name in files if name in compiled}
    pending = [name for name in files if name not in compiled]

    def give(source: str) -> None:
        covered = [name for name in pending if name in units.get(source, ())]
        runs.setdefault(source, []).extend(covered)
        for name in covered:
            pending.remove(name)

    for source in list(runs):
        give(source)
    candidates = sorted(source for source in compiled if source in units)
    while pending and candidates:
        best = max(candidates, key=lambda source: len(units[source].intersection(pending)))
        if not units[best].intersection(pending):
            break
        give(best)
    checked = set(runs).union(*runs.values())
    return list(runs.items()), [name for name in files if name not in checked]


def tidy(root: Path, out: Path, files: list[str],
         ranges: dict[str, list[tuple[int, int]] | None]) -> tuple[bool, str]:
    """clang-tidy over the changed lines of |files|; prints what it finds."""
    built = subprocess.run(command("build", "--out", out, root=root),
                           cwd=root, capture_output=True, text=True, errors="replace")
    if built.returncode != 0:
        print("\n".join((built.stdout + built.stderr).splitlines()[-30:]))
        return False, "the build failed"
    tools = sorted(root.glob("prebuilt/clang/*/bin/clang-tidy"))
    if not tools:
        return False, "no clang-tidy: expected prebuilt/clang/*/bin/clang-tidy"
    database = json.loads((out / "compile_commands.json").read_text())
    compiled = {relative(entry["file"], Path(entry["directory"]), root) for entry in database}
    deps = subprocess.run([str(root / "prebuilt/ninja/ninja"), "-C", str(out), "-t", "deps"],
                          capture_output=True, text=True, check=True).stdout
    runs, skipped = tidy_plan(files, parse_deps(deps, root, out), compiled)

    def one(run: tuple[str, list[str]]) -> list[str]:
        source, headers = run
        judged = ([source] if source in files else []) + headers
        line_filter = [{"name": name} if ranges[name] is None
                       else {"name": name, "lines": ranges[name]} for name in judged]
        command = [str(tools[-1]), "-p", str(out), "--quiet", "--warnings-as-errors=*",
                   f"--line-filter={json.dumps(line_filter)}"]
        if headers:
            command.append(f"--header-filter=(^|/)({'|'.join(map(re.escape, headers))})$")
        done = subprocess.run([*command, source], cwd=root, capture_output=True, text=True,
                              errors="replace")
        found = [line for line in done.stdout.splitlines() if DIAGNOSTIC.search(line)]
        if done.returncode != 0 and not found:
            found = [f"{source}: clang-tidy failed: {done.stderr.strip()[-300:]}"]
        return found

    with host_gate.build(), jobs.stage("tidy") as stage:
        with concurrent.futures.ThreadPoolExecutor(host_gate.build_jobs()) as pool:
            # A header two sources compile reports each finding twice.
            found = list(dict.fromkeys(line for lines in pool.map(one, runs) for line in lines))
        stage.ok = not found
    for line in found:
        # The compiler names files from the build directory; print them from
        # the root, where they can be opened.
        path, separator, rest = line.partition(":")
        if path.startswith(("..", "/")):
            path = relative(path, out, root)
        print(path + separator + rest)
    detail = f"{len(files) - len(skipped)} files"
    if found:
        detail += f", {len(found)} findings"
    if skipped:
        detail += f" · not checked, this build does not compile them: {', '.join(skipped)}"
    return not found, detail


def run_tool(root: Path, words: list[str], arguments: list[str]) -> tuple[int, str]:
    done = subprocess.run(command(*words, *arguments, root=root), cwd=root,
                          capture_output=True, text=True, errors="replace")
    return done.returncode, done.stdout + done.stderr


def step(root: Path, words: list[str], arguments: list[str]) -> tuple[bool, list[str]]:
    """Runs one checker; prints its output if it fails. Also says which files
    it rewrote."""
    status, output = run_tool(root, words, arguments)
    if status != 0:
        print(output.rstrip())
    return status == 0, re.findall(r"^(.+?): formatted: reformatted", output, re.M)


def lint(root: Path, files: list[str], fix: bool) -> bool:
    """The checks that read |files| alone: their layout, documents and
    comments."""
    results = []

    def verdict(name: str, ok: bool, detail: str = "") -> None:
        results.append(ci.report(name, ok, detail))

    for name, words, suffixes in ci.CHECKS:
        chosen = [path for path in files if path.endswith(suffixes)]
        if not chosen:
            verdict(name, True, "no such files")
            continue
        if fix:
            words = [word for word in words if word != "--check"]
        ok, rewritten = step(root, words, chosen)
        verdict(name, ok, f"rewrote {', '.join(rewritten)}" if rewritten else "")

    # It finds its own files: |files| has no deleted header, whose document must go too.
    verdict("api-docs", step(root, ["check", "api", "--check"], [])[0])

    touched = [path for path in files if path.endswith(ci.SOURCE_SUFFIXES + ci.GN_SUFFIXES)]
    if not touched:
        verdict("comments", True, "no such files")
    else:
        ok, _ = step(root, ["check", "comments", "eyesight"], [*(["--fix"] if fix else []), *touched])
        if any(path.startswith(("kernel/", "system/")) and path.endswith(ci.SOURCE_SUFFIXES)
               for path in touched):
            ok = step(root, ["check", "comments"], [])[0] and ok
        verdict("comments", ok)
    return all(results)


def check(root: Path, out: Path, files: list[str], fix: bool) -> bool:
    jobs.plan(*stages(files))
    with jobs.stage("lint") as stage:
        clean = stage.ok = lint(root, files, fix)

    new = set(untracked(root))
    diff = gitdiff.repo_diff(root)
    ranges = {path: None if path in new else
              gitdiff.changed_ranges(gitdiff.diff_section(diff, path))
              for path in files if path.endswith(UNITS + HEADERS)}
    cpp = [path for path, lines in ranges.items() if lines != []]
    if cpp:
        return ci.report("tidy", *tidy(root, out, cpp, ranges)) and clean
    for name in stages(files)[1:]:
        jobs.skip(name, "nothing-to-check")
    ci.report("tidy", True, "no such files")
    return clean


def main(argv: list[str], root: Path = ROOT) -> int:
    parser = argparse.ArgumentParser(prog="ours check", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--base", metavar="REV", help="also what was committed since REV")
    parser.add_argument("--fix", action="store_true", help="rewrite what a tool can rewrite")
    parser.add_argument("--out", default=DEFAULT_OUT, help=f"build directory (default: {DEFAULT_OUT})")
    args = parser.parse_args(argv)
    if args.base:
        # The checkers judge lines against this revision (tools/ours/common/gitdiff.py).
        try:
            os.environ[gitdiff.BASE_VARIABLE] = ci.merge_base(args.base, cwd=root)
        except ci.CiError as error:
            ci.report("check", False, str(error))
            return 1
    files = [path for path in changed_files(root, gitdiff.base_rev())
             if not path.startswith(NOT_JUDGED)]
    if not files and not any(not path.startswith(NOT_JUDGED)
                             for path in deleted_files(root, gitdiff.base_rev())):
        hint = "" if args.base else "; --base REV also checks what you committed since REV"
        print(f"check: nothing changed{hint}")
        return 0
    print(f"check: {len(files)} changed file(s)", flush=True)
    return 0 if check(root, (root / args.out).resolve(), files, args.fix) else 1

