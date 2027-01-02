#!/usr/bin/env python3
"""What a commit needs, in one command.

    ./ours commit                      check and test what you changed
    ./ours commit -m MSG [PATH...]     then stage the paths and commit
    ./ours commit --full               everything, before merging
    ./ours commit --plan               say what would run

It runs `./ours check`, then only what the changed files call for
(build/test_scopes.json): the layout test for documents and comments, the
tools' unit tests for tools, host tests + boots + zero ktest for userspace-only
changes, only the affected module's ktest suites for kernel module changes, and
the fast core smoke set for foundational changes. Neither the unit tests nor a
boot run again over content that has passed them. --full runs every kernel test
locally; CI always runs --all.

With -m or -F it stages the paths and commits the index; without paths the
index as it is. Nothing is committed unless everything passed and no file a
boot depends on changed meanwhile. What is tested is the working tree, so it
names what is in it and not in the commit.

Design: .agents/tasks/scoped-verify/DESIGN.md.
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
from collections.abc import Callable
from pathlib import Path

from ours import ROOT, command
from ours.check import run as check_run
from ours.common import jobs
from ours.common.gitdiff import git_env
from ours.test import ledger, plan, profiles, scopes
from ours.test import run as test_run

DEFAULT_OUT = "out/bringup.x86"
UNITTEST = [sys.executable, "-m", "unittest", "discover", "-q", "-b", "-s", "tools/ours/tests", "-p"]
TOOL_TESTS = [*UNITTEST, "test_*.py"]
# It holds documents to the tools' layout, so any change can break it (1 s).
LAYOUT_TEST = [*UNITTEST, "test_layout.py"]
# Holds kernel/tests/*.cpp to build/test_scopes.json (0.08 s).
SCOPES_TEST = [*UNITTEST, "test_scopes.py"]
LISTED = 4  # paths named in the line about what is left out of a commit


def say(text: str) -> None:
    print(f"{'commit':<10} {text}", flush=True)


def git(root: Path, *arguments: str) -> subprocess.CompletedProcess:
    return subprocess.run(["git", *arguments], cwd=root, capture_output=True, text=True,
                          env=git_env())


def ktest_plan_for(root: Path, changes: list[str], base: str, full: bool) -> scopes.KtestPlan:
    if full:
        return scopes.KtestPlan("all", (), ("all",))
    if not (root / scopes.FILE).is_file():
        return scopes.KtestPlan("all", (), ("all",))
    integration = base != "HEAD"
    return scopes.resolve(root, plan.boot_paths(root, changes, base), integration=integration)


def unit_tests(words: list[str], run: Callable[[list[str]], int]) -> bool:
    # Sealed: some of them run commands, whose stages are not this commit's.
    with jobs.stage("tool-tests", sealed=True) as stage:
        stage.ok = run(words) == 0
    return stage.ok


def tool_tests(root: Path, force: bool, run: Callable[[list[str]], int]) -> bool:
    content = ledger.digest(root, documents=True)
    name = content and f"tools-{content}"
    passed = None if force else ledger.covered_plan(name, "all")
    if passed:
        say(f"tool tests not repeated: this tree passed them at {passed['when']} in {passed['root']}")
        jobs.skip("tool-tests", "passed-before")
        return True
    ok = unit_tests(TOOL_TESTS, run)
    if ok and name and ledger.digest(root, documents=True) == content:
        ledger.record_plan(name, "all", (), root)
    return ok


def boot_stages(root: Path, ktest_plan: scopes.KtestPlan) -> list[str]:
    """What the `./ours test` that boot() runs goes through."""
    return test_run.stages(
        profiles.load(root).get("default"),
        host=ktest_plan.host_prefixes != (),
        ktest=ktest_plan.mode != "none",
        boots_override=ktest_plan.boots,
    )


def boot(root: Path, out: str, ktest_plan: scopes.KtestPlan, force: bool,
         run: Callable[[list[str]], int]) -> bool:
    name = ledger.key(ledger.digest(root), root, (root / out).resolve(), os.environ)
    passed = None if force else ledger.covered_plan(name, ktest_plan.mode, ktest_plan.suites)
    if passed:
        say(f"boot not repeated: this content passed it at {passed['when']} in {passed['root']}")
        for stage in boot_stages(root, ktest_plan):
            jobs.skip(stage, "passed-before")
        return True
    if ktest_plan.mode == "all":
        flags = ["--all"]
    elif ktest_plan.mode == "none":
        flags = ["--no-ktest"]
    else:
        flags = [word for suite in ktest_plan.suites for word in ("--ktest", suite)]
    if not ktest_plan.boots:
        flags.append("--no-boot")
    elif len(ktest_plan.boots) == 1:
        flags += ["--only", ktest_plan.boots[0]]
    if ktest_plan.host_prefixes == ():
        flags.append("--no-host-tests")
    elif ktest_plan.host_prefixes is not None:
        flags += [word for prefix in ktest_plan.host_prefixes for word in ("--host-prefix", prefix)]
    if force:
        flags.append("--force")
    return run(command("test", "--out", out, *flags, root=root)) == 0


def commit(root: Path, messages: list[str], message_file: str | None, paths: list[str]) -> bool:
    here = Path.cwd().resolve()
    where = here if here.is_relative_to(root) else root  # relative paths mean what was typed
    if paths:
        added = git(where, "add", "--", *paths)
        if added.returncode != 0:
            say(f"FAIL  {added.stderr.strip()}")
            return False
    # "XY path": Y is what the working tree holds beyond the index.
    left = [entry[3:] for entry in
            git(root, "status", "--porcelain=v1", "-z", "--no-renames").stdout.split("\0")
            if entry and entry[1] != " "]
    if left:
        more = f" and {len(left) - LISTED} more" if len(left) > LISTED else ""
        say(f"tested with these, which are not in the commit: {', '.join(left[:LISTED])}{more}")
    words = [word for message in messages for word in ("-m", message)]
    if message_file:
        words += ["-F", message_file]
    done = git(where, "commit", "-q", *words)
    if done.returncode != 0:
        say(f"FAIL  git commit:\n{(done.stdout + done.stderr).strip()}")
        return False
    if done.stderr.strip():  # what the git hooks said: a skipped check, a closed ticket
        say(done.stderr.strip())
    say(git(root, "log", "-1", "--format=%h %s").stdout.strip())
    return True


def _head_tree(root: Path) -> str | None:
    done = git(root, "rev-parse", "--verify", "--quiet", "HEAD^{tree}")
    return done.stdout.strip() if done.returncode == 0 and done.stdout.strip() else None


def _is_clean(root: Path) -> bool:
    done = git(root, "status", "--porcelain=v1", "-z", "--no-renames", "--untracked-files=all",
               "--ignore-submodules=none")
    return done.returncode == 0 and not done.stdout


def _record_verified_tree(
    root: Path,
    needed: frozenset[str],
    ktest_plan: scopes.KtestPlan | None,
) -> None:
    """Records a tree-OID pass in the shared ledger when the verified HEAD tree
    matches the tested working tree."""
    if not _is_clean(root):
        return
    tree_oid = _head_tree(root)
    if not tree_oid:
        return
    full_boot = (
        ktest_plan is not None
        and ktest_plan.boots == scopes.ALL_BOOTS
        and ktest_plan.host_prefixes is None
    )
    mode = ktest_plan.mode if full_boot else None
    suites = ktest_plan.suites if full_boot else ()
    tools_ok = plan.TOOLS in needed
    if mode is not None or tools_ok:
        ledger.record_tree(tree_oid, mode, suites, root, tools_ok=tools_ok)


def main(argv: list[str], root: Path = ROOT,
         run: Callable[[list[str]], int] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="ours commit", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-m", dest="messages", action="append", default=[], metavar="MSG",
                        help="commit with this message; again for another paragraph")
    parser.add_argument("-F", dest="message_file", metavar="FILE", help="commit with this file's message")
    parser.add_argument("--full", action="store_true", help="every test, whatever changed")
    parser.add_argument("--plan", action="store_true", help="say what would run, run nothing")
    parser.add_argument("--force", action="store_true", help="run even over content that passed")
    parser.add_argument("--base", default="HEAD", metavar="REV", help="also what was committed since REV")
    parser.add_argument("--out", default=DEFAULT_OUT, help=f"build directory (default: {DEFAULT_OUT})")
    parser.add_argument("paths", nargs="*", metavar="PATH", help="what to stage and commit")
    args = parser.parse_intermixed_args(argv)
    run = run or (lambda words: subprocess.run(words, cwd=root).returncode)

    committing = bool(args.messages or args.message_file)
    if args.paths and not committing:
        parser.error("paths are what to commit: give -m or -F with them")
    if committing and not args.paths and git(root, "diff", "--cached", "--quiet").returncode == 0:
        parser.error("nothing is staged: name the paths to commit")

    changes = plan.changed_files(root, args.base)
    if not changes and not args.full:
        say("nothing changed; --base REV judges your commits, --full runs everything")
        return 0
    needed = plan.EVERYTHING if args.full else plan.make(root, changes, args.base)
    ktest_plan = ktest_plan_for(root, changes, args.base, args.full) if plan.BOOT in needed else None
    steps = ["check"] if changes else []
    if plan.TOOLS in needed:
        steps.append("tool tests")
    if plan.BOOT in needed and ktest_plan is not None:
        if ktest_plan.host_prefixes is None:
            host_desc = "host tests"
        elif ktest_plan.host_prefixes == ():
            host_desc = "no host tests"
        else:
            host_desc = f"host tests [{', '.join(ktest_plan.host_prefixes)}]"
        if not ktest_plan.boots:
            boot_desc = "no boots (host-only)"
        elif len(ktest_plan.boots) == 1:
            boot_desc = f"{ktest_plan.boots[0]} boot only"
        else:
            boot_desc = "boots"
        if ktest_plan.mode == "all":
            kernel = "every kernel test"
        elif ktest_plan.mode == "none":
            kernel = f"no ktest ({', '.join(ktest_plan.reasons) or 'disabled'})"
        else:
            kernel = f"ktest [{', '.join(ktest_plan.reasons)}: {len(ktest_plan.suites)} suite(s)]"
        steps.append(f"{host_desc}, {boot_desc}, {kernel}")
    say(f"{len(changes)} changed file(s): {'; '.join(steps)}")
    if args.plan:
        return 0

    scopes_test = any(path.startswith(scopes.KERNEL_TESTS_DIR) for path in changes)
    there = [path for path in changes if (root / path).is_file()]
    jobs.plan(*check_run.stages(there, set(changes) - set(there)),
              *["tool-tests"] * (plan.TOOLS in needed or bool(changes)),
              *["tool-tests"] * (plan.TOOLS not in needed and scopes_test),
              *(boot_stages(root, ktest_plan) if ktest_plan is not None else []),
              *["commit"] * committing)

    since = ["--base", args.base] if args.base != "HEAD" else []
    tested = ledger.digest(root)
    failed = None
    if changes and run(command("check", "--out", args.out, *since, root=root)) != 0:
        failed = "check"
    elif plan.TOOLS in needed and not tool_tests(root, args.force, run):
        failed = "tool tests"
    elif plan.TOOLS not in needed and changes and not unit_tests(LAYOUT_TEST, run):
        failed = "layout test"
    elif plan.TOOLS not in needed and scopes_test and not unit_tests(SCOPES_TEST, run):
        failed = "scopes test"
    elif plan.BOOT in needed and ktest_plan is not None \
            and not boot(root, args.out, ktest_plan, args.force, run):
        failed = "test"
    if failed:
        say(f"FAIL  {failed} failed; nothing committed")
        return 1
    # Other sessions edit a shared folder while a boot runs, and what they wrote
    # has been through none of this.
    if committing and ledger.digest(root) != tested:
        say("FAIL  the tree changed while it was being tested; nothing committed, run it again")
        return 1
    if committing:
        with jobs.stage("commit") as stage:
            stage.ok = commit(root, args.messages, args.message_file, args.paths)
        if stage.ok:
            _record_verified_tree(root, needed, ktest_plan)
        return int(not stage.ok)
    _record_verified_tree(root, needed, ktest_plan)
    return 0
