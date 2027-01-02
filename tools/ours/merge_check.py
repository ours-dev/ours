# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""What stands between a branch and its target trunk (develop, or newest baseline/*).

    ./ours merge-check BRANCH [--into TARGET]                      before the merge
    ./ours merge-check --after BRANCH [--into TARGET] [--dirty N]  after it

It judges merging BRANCH into TARGET (defaults to local `develop` when present,
otherwise the newest local `baseline/*`), in the worktree that has TARGET
checked out; it may be started from any worktree. It changes nothing:
stashing, merging and resolving are for whoever runs it, by the skill `merge`.

Before the merge, the last line is the verdict and the exit status says it too:

    0  merge now
    3  a few quiet files are in the way: set them aside, as the skill says
    4  stop: the reasons are listed
    5  nothing to merge: the baseline has BRANCH already

A file in the way whose content is BRANCH's already is listed apart: nothing of
it can be lost, but git refuses to merge over it all the same.

After the merge:

    0  landed with BRANCH's own tree, which needs no new boot
    3  landed as a tree of its own: boot it
    4  look: it did not land, something is staged, or the count of dirty paths
       is not N

2 is for what could not be checked. Dirty paths are counted one a file, also in
an untracked directory, which `git status --short` shows as one line.
"""
from __future__ import annotations

import argparse
import os
import re
import shlex
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from datetime import datetime, timedelta
from pathlib import Path

from ours.common.gitdiff import git_env

MERGE = LANDED = 0
UNCHECKED = 2  # argparse's own status for a bad command line
FEW_COLLIDE = NEW_TREE = 3
STOP = 4
NOTHING = 5

# Named in the skill `merge`, which says why.
FEW = 5
QUIET = timedelta(hours=2)

MINIMUM_GIT = (2, 38)  # the first with `git merge-tree --write-tree`
SHOWN = 10             # paths of a list that nobody has to act on one by one
LINK, SUBMODULE = "120000", "160000"
ABSENT = "000000"


class CheckError(RuntimeError):
    """Something could not be checked."""


@dataclass(frozen=True)
class Entry:
    """A path as a merge of the branch would leave it."""
    mode: str
    blob: str
    added: bool


@dataclass(frozen=True)
class Collision:
    path: str
    kind: str
    identical: bool
    age: timedelta


@dataclass(frozen=True)
class Status:
    """What is not committed in a worktree: XY of git-status(1) by path."""
    entries: dict[str, str]

    @property
    def staged(self) -> list[str]:
        # An unmerged path counts: its merge is not over.
        return [path for path, xy in self.entries.items() if xy[0] not in " ?"]


def run_git(*args: str, cwd: Path, objects: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    # Without the optional locks `git status` does not write the index it has
    # refreshed, which another session may be about to use.
    env = {**git_env(), "GIT_OPTIONAL_LOCKS": "0", **(objects or {})}
    return subprocess.run(["git", *args], cwd=cwd, env=env, capture_output=True,
                          encoding="utf-8", errors="surrogateescape")


def git(*args: str, cwd: Path) -> str:
    done = run_git(*args, cwd=cwd)
    if done.returncode:
        raise CheckError(f"git {args[0]}: {(done.stderr.strip().splitlines() or ['failed'])[-1]}")
    return done.stdout


def shown(path: str) -> str:
    """|path| as a shell takes it."""
    return shlex.quote(path.encode("utf-8", "surrogateescape").decode("utf-8", "backslashreplace"))


def listed(paths: list[str]) -> list[str]:
    rest = len(paths) - SHOWN
    return [f"  {shown(path)}" for path in paths[:SHOWN]] + ([f"  ... and {rest} more"] if rest > 0 else [])


def counted(number: int, noun: str) -> str:
    return f"{number} {noun}{'' if number == 1 else 's'}"


def ago(age: timedelta) -> str:
    minutes = int(age.total_seconds() // 60)
    for unit, size in (("day", 1440), ("hour", 60)):
        if minutes >= size:
            return f"{counted(minutes // size, unit)} ago"
    return f"{counted(max(minutes, 0), 'minute')} ago"


def require_git(cwd: Path) -> None:
    version = git("version", cwd=cwd)
    match = re.search(r"(\d+)\.(\d+)", version)
    if not match or (int(match[1]), int(match[2])) < MINIMUM_GIT:
        raise CheckError(f"needs git {MINIMUM_GIT[0]}.{MINIMUM_GIT[1]} or newer, and this is {version.strip()}")


def newest_baseline(cwd: Path) -> str:
    # By the date in the name: a late commit does not make an old one newer.
    names = git("for-each-ref", "--sort=refname", "--format=%(refname)", "refs/heads/baseline/", cwd=cwd).split()
    if not names:
        raise CheckError("there is no local develop or baseline/* branch")
    return names[-1].removeprefix("refs/heads/")


def default_target(cwd: Path) -> str:
    """The daily integration target: local `develop` if present, else newest `baseline/*`."""
    if run_git("rev-parse", "--verify", "--quiet", "refs/heads/develop^{commit}", cwd=cwd).returncode == 0:
        return "develop"
    return newest_baseline(cwd)


def worktree_of(branch: str, cwd: Path) -> Path | None:
    tree = ""
    for line in git("worktree", "list", "--porcelain", "-z", cwd=cwd).split("\0"):
        if line.startswith("worktree "):
            tree = line[len("worktree "):]
        elif line == f"branch refs/heads/{branch}" and Path(tree).is_dir():
            return Path(tree)
    return None


def tip_of(branch: str, cwd: Path) -> str:
    done = run_git("rev-parse", "--verify", "--quiet", f"refs/heads/{branch}^{{commit}}", cwd=cwd)
    if done.returncode:
        raise CheckError(f"there is no local branch {branch}")
    return done.stdout.strip()


def is_ancestor(old: str, new: str, cwd: Path) -> bool:
    done = run_git("merge-base", "--is-ancestor", old, new, cwd=cwd)
    if done.returncode not in (0, 1):
        raise CheckError(f"git merge-base: {done.stderr.strip()}")
    return done.returncode == 0


def status_of(tree: Path) -> Status:
    # Renames are off so that each path is an entry of its own, and submodules
    # are not hidden by a setting of the user's. A repository inside this one is
    # shown as a directory, with a slash.
    out = git("status", "--porcelain=v1", "-z", "--no-renames", "--untracked-files=all",
              "--ignore-submodules=none", cwd=tree)
    return Status({entry[3:].rstrip("/"): entry[:2] for entry in out.split("\0") if entry})


def written_by(base: str, tip: str, cwd: Path) -> dict[str, Entry]:
    """What changed from |base| to |tip|. A rename is a deletion and an
    addition, since the merge touches both paths."""
    fields = git("diff-tree", "-r", "-z", "--raw", "--no-renames", "--no-abbrev", base, tip, cwd=cwd).split("\0")
    written = {}
    for head, path in zip(fields[::2], fields[1::2]):
        _, mode, _, blob, change = head.split(" ")
        written[path] = Entry(mode, blob, change == "A")
    return written


def is_identical(tree: Path, path: str, entry: Entry) -> bool:
    """Whether |path| in the worktree is already what the branch has there."""
    file = tree / path
    if not os.path.lexists(file):
        return entry.mode == ABSENT
    if file.is_symlink():
        if entry.mode != LINK:
            return False
        target = git("cat-file", "blob", entry.blob, cwd=tree)
        return os.fsencode(os.readlink(file)) == target.encode("utf-8", "surrogateescape")
    if not file.is_file() or entry.mode in (ABSENT, LINK, SUBMODULE):
        return False
    if (entry.mode == "100755") != bool(file.stat().st_mode & 0o100):
        return False
    # hash-object converts line ends as `git add` would.
    return git("hash-object", "--", path, cwd=tree).strip() == entry.blob


def age_of(tree: Path, path: str, now: datetime) -> timedelta:
    """How long since |path| changed. A deleted file has no time of its own;
    its directory's is no older than the deletion."""
    file = tree / path
    while not os.path.lexists(file):
        file = file.parent
    return timedelta(seconds=now.timestamp() - file.lstat().st_mtime)


def collisions(tree: Path, status: Status, written: dict[str, Entry], now: datetime) -> list[Collision]:
    found: dict[str, str] = {}
    directories = {str(parent) for path in written for parent in Path(path).parents}
    for path, xy in status.entries.items():
        # A file also collides with one the branch has inside a directory of
        # that name, and the other way round.
        if path in written or path in directories or any(str(p) in written for p in Path(path).parents):
            found[path] = "untracked" if xy == "??" else "deleted" if xy[1] == "D" else "modified"
    # Ignored files are not in the status, and `git merge` overwrites them
    # without a word. A path new since the merge base may be one the baseline
    # has added too, so being tracked is asked of the checkout. Where case does
    # not count, a file the branch only renames to another case is found under
    # its new name and is no collision.
    removed = {path.casefold() for path, entry in written.items() if entry.mode == ABSENT}
    tracked = set(git("ls-files", "-z", cwd=tree).split("\0"))
    for path, entry in written.items():
        file = tree / path
        if (entry.added and path not in found and path not in tracked and path.casefold() not in removed
                and os.path.lexists(file) and (file.is_symlink() or not file.is_dir())):
            found[path] = "ignored"
    return [Collision(path, kind, path in written and is_identical(tree, path, written[path]),
                      age_of(tree, path, now)) for path, kind in sorted(found.items())]


def conflicts(ours: str, theirs: str, cwd: Path) -> list[str]:
    """The paths a merge of the two commits would conflict in."""
    objects = git("rev-parse", "--path-format=absolute", "--git-path", "objects", cwd=cwd).strip()
    # merge-tree stores the merged files; here they go where they are deleted.
    with tempfile.TemporaryDirectory() as scratch:
        done = run_git("merge-tree", "--write-tree", "-z", "--name-only", "--no-messages", ours, theirs, cwd=cwd,
                       objects={"GIT_OBJECT_DIRECTORY": scratch, "GIT_ALTERNATE_OBJECT_DIRECTORIES": objects})
    if done.returncode not in (0, 1):
        raise CheckError(f"git merge-tree: {done.stderr.strip()}")
    return [path for path in done.stdout.split("\0")[1:] if path]


def before(branch: str, now: datetime, cwd: Path, into: str | None = None) -> int:
    baseline, tree = target_checkout(cwd, into)
    ours, theirs = tip_of(baseline, cwd), tip_of(branch, cwd)
    print(f"{branch} {theirs[:9]} into {baseline} {ours[:9]}, in {tree}")

    left_out = 0
    own = worktree_of(branch, cwd)
    if own and own != tree and (uncommitted := list(status_of(own).entries)):
        left_out = len(uncommitted)
        print(f"not committed in {own}, so not in the merge:", *listed(uncommitted), sep="\n")
    leaving = f"; {counted(left_out, 'uncommitted path')} of {branch}'s worktree left out" if left_out else ""

    if is_ancestor(theirs, ours, cwd):
        print(f"verdict: nothing to merge, {branch} is already in {baseline}{leaving}")
        return NOTHING

    reasons = []
    if is_ancestor(ours, theirs, cwd):
        base = ours
        print(f"order: {baseline} is in {branch}, so the merge cannot conflict")
    else:
        reasons.append(f"{baseline} is not in {branch}: merge it into the branch first and verify there")
        done = run_git("merge-base", ours, theirs, cwd=cwd)
        if done.returncode:
            raise CheckError(f"{branch} and {baseline} have no commit in common")
        base = done.stdout.strip()
        if conflicting := conflicts(ours, theirs, cwd):
            print(f"{baseline} and {branch} would conflict in:", *listed(conflicting), sep="\n")
        else:
            print(f"{baseline} and {branch} would not conflict")

    status = status_of(tree)
    written = written_by(base, theirs, cwd)
    print(f"the merge writes {counted(len(written), 'path')}; the checkout has "
          f"{counted(len(status.entries), 'dirty path')}")
    if status.staged:
        reasons.append("staged entries would ride along in the merge commit, and are another session's to unstage")
        print("staged:", *listed(status.staged), sep="\n")

    found = collisions(tree, status, written, now)
    identical = [each for each in found if each.identical]
    real = [each for each in found if not each.identical]
    if real:
        print("in the way:")
        for each in real:
            print(f"  {shown(each.path)}  {each.kind}, changed {ago(each.age)}")
    # git overwrites an ignored file unasked, and an identical one loses nothing.
    refused = [each for each in identical if each.kind != "ignored"]
    if refused:
        print(f"identical to {branch}'s, but git refuses to merge over them:",
              *(f"  {shown(each.path)}  {each.kind}" for each in refused), sep="\n")
    if len(real) > FEW:
        reasons.append(f"{len(real)} files are in the way, more than {FEW}: ask the user")
    if live := [each for each in real if each.age < QUIET]:
        reasons.append(f"{counted(len(live), 'file')} in the way changed less than {ago(QUIET)}, "
                       "so a session is at work: ask the user")

    if reasons:
        print("verdict: stop", *(f"  - {reason}" for reason in reasons), sep="\n")
        return STOP
    if refused:
        print("set the identical ones aside in that checkout, and after the merge drop this stash instead of popping it:",
              f"  git stash push -u -m {shown('merge-check: already in ' + branch)} -- "
              + " ".join(shown(each.path) for each in refused), sep="\n")
    # What was identical is clean once the branch's commit has it.
    into_flag = f" --into {shown(into)}" if into else ""
    print(f"after the merge: ./ours merge-check --after {shown(branch)}{into_flag} --dirty {len(status.entries) - len(refused)}")
    if real or refused:
        what = [f"{counted(len(real), 'quiet file')} in the way"] if real else []
        what += [f"{counted(len(refused), 'identical file')} to set aside"] if refused else []
        print(f"verdict: {' and '.join(what)}, then merge{leaving}")
        return FEW_COLLIDE
    print(f"verdict: merge now{leaving}")
    return MERGE


def merge_of(tip: str, baseline: str, cwd: Path) -> str:
    """The commit |tip| landed on |baseline| with: the merge that has it as a
    parent, or the baseline's own tip when it landed without one."""
    for line in git("rev-list", "--first-parent", "--merges", "--parents", f"{tip}..{baseline}", cwd=cwd).splitlines():
        commit, _, *merged = line.split()
        if tip in merged:
            return commit
    return baseline


def after(branch: str, dirty: int | None, cwd: Path, into: str | None = None) -> int:
    baseline, tree = target_checkout(cwd, into)
    head, tip = tip_of(baseline, cwd), tip_of(branch, cwd)
    reasons = []
    differing: list[str] = []
    if is_ancestor(tip, head, cwd):
        commit = merge_of(tip, head, cwd)
        differing = list(written_by(tip, commit, cwd))
        if differing:
            print(f"{commit[:9]} is not {branch}'s tree; they differ in:", *listed(differing), sep="\n")
        else:
            print(f"{commit[:9]} has {branch}'s own tree: if that was verified, it needs no new boot")
    else:
        reasons.append(f"{branch} is not in {baseline}")

    status = status_of(tree)
    count = counted(len(status.entries), "dirty path")
    if dirty is not None and len(status.entries) != dirty:
        reasons.append(f"{count}, not the {dirty} expected")
    else:
        print(f"{count} in {tree}{'' if dirty is None else ', as expected'}")
    if status.staged:
        reasons.append("something is staged")
        print("staged:", *listed(status.staged), sep="\n")

    if reasons:
        print("verdict: look", *(f"  - {reason}" for reason in reasons), sep="\n")
        return STOP
    print("verdict: landed" + (" as a new tree: boot it" if differing else ""))
    return NEW_TREE if differing else LANDED


def target_checkout(cwd: Path, into: str | None = None) -> tuple[str, Path]:
    require_git(cwd)
    target = into or default_target(cwd)
    tip_of(target, cwd)
    tree = worktree_of(target, cwd)
    if tree is None:
        raise CheckError(f"{target} is not checked out in any worktree")
    return target, tree


def baseline_checkout(cwd: Path) -> tuple[str, Path]:
    return target_checkout(cwd)


def main(argv: list[str], now: datetime | None = None, cwd: Path | None = None) -> int:
    parser = argparse.ArgumentParser(prog="ours merge-check", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("branch", metavar="BRANCH", help="a local branch")
    parser.add_argument("--into", metavar="TARGET",
                        help="target branch to merge into (default: develop, else newest baseline/*)")
    parser.add_argument("--after", action="store_true", help="check a merge that was made")
    parser.add_argument("--dirty", type=int, metavar="N",
                        help="with --after: the count of dirty paths there should be")
    args = parser.parse_args(argv)
    if args.dirty is not None and not args.after:
        parser.error("--dirty goes with --after")
    cwd = cwd or Path.cwd()
    try:
        if args.after:
            return after(args.branch, args.dirty, cwd, into=args.into)
        return before(args.branch, now or datetime.now().astimezone(), cwd, into=args.into)
    except CheckError as error:
        print(f"merge-check: {error}", file=sys.stderr)
        return UNCHECKED
