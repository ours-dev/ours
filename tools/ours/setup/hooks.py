#!/usr/bin/env python3
"""Turn on the repo's git hooks in this worktree.

    ./ours setup hooks                   # enable in current worktree
    ./ours setup hooks PATH|BRANCH ...   # enable in specific worktree(s)
    ./ours setup hooks --all-worktrees   # enable in every ready worktree
    ./ours setup hooks --check           # report only; exit 1 if not enabled
    ./ours setup hooks --claude-hook     # Claude Code SessionStart

The hooks live in .githooks/ and are switched on by core.hooksPath. That is set
per worktree, not repository-wide, on purpose: the worktrees of one repository
share a single .git/config, and several of them sit on branches that predate the
current pre-commit. Set for all, each of those would start running the old one,
which fails every commit where clang-format is not on PATH. Per worktree it goes
through extensions.worktreeConfig, which gives each worktree its own config file.
Enabling hooks also configures `--no-ff` per worktree for protected trunks
(`main`, `develop`, and local `baseline/*`) so plain `git merge` cannot bypass
`.githooks/pre-merge-commit` via fast-forward.

post-commit and post-merge come with it: they close the tickets whose fix landed
(./ours ticket landed). They cannot fail a commit or a merge and do nothing where
that command is missing, so they are not part of what a worktree has to have.

A worktree is only enabled if it has the scripts the hook calls, so adopting the
commits that bring them is what opts a worktree in, and an old branch is left
alone. The Claude Code SessionStart hook in .claude/settings.json runs this, so
a worktree with those commits turns its hooks on the first time a session opens
in it. An existing core.hooksPath that points elsewhere is never overridden.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path
from typing import Optional

from ours.common import gitdiff

HOOKS_DIR = ".githooks"
# What the current pre-commit calls. A worktree missing any of it predates the hook.
REQUIRED = (".githooks/pre-commit", "tools/ours/__init__.py", "tools/ours/cli.py", "tools/ours/check/__init__.py",
            "tools/ours/check/format.py", "tools/ours/check/docs.py", "tools/ours/check/comments.py",
            "tools/ours/common/__init__.py", "tools/ours/common/gitdiff.py", "tools/ours/common/claude_hook.py")
TOOLS = (("check", "fmt", "cpp"), ("check", "fmt", "gn"), ("check", "docs"), ("check", "comments", "eyesight"))  # the commands it runs
# What the current pre-commit names. An older one formatted whole files itself, or ran scripts/.
CURRENT_MARKER = "tools/ours/cli.py"


def git(top: Path, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["git", *args], cwd=top, capture_output=True, text=True, env=gitdiff.git_env())


def worktree_top(start: Path) -> Optional[Path]:
    try:
        result = git(start, "rev-parse", "--show-toplevel")
    except OSError:
        return None
    return Path(result.stdout.strip()).resolve() if result.returncode == 0 and result.stdout.strip() else None


def hooks_path(top: Path) -> Optional[str]:
    """The core.hooksPath in effect for this worktree, wherever it is set."""
    result = git(top, "config", "--get", "core.hooksPath")
    return result.stdout.strip() or None if result.returncode == 0 else None


def protected_branches(top: Path) -> list[str]:
    """Protected trunk names to configure with `--no-ff`: `main`, `develop`,
    plus every existing local `baseline/*` branch."""
    branches = ["main", "develop"]
    result = git(top, "for-each-ref", "--format=%(refname:short)", "refs/heads/baseline/")
    if result.returncode == 0:
        for name in result.stdout.splitlines():
            name = name.strip()
            if name and name not in branches:
                branches.append(name)
    return branches


def ensure_protected_no_ff(top: Path) -> None:
    """Configures `branch.<trunk>.mergeoptions = --no-ff` in this worktree's
    config (without overriding existing user settings) so plain `git merge` on
    a protected trunk creates a merge commit and invokes `pre-merge-commit`."""
    for branch in protected_branches(top):
        key = f"branch.{branch}.mergeoptions"
        existing = git(top, "config", "--get", key)
        if existing.returncode == 0 and existing.stdout.strip():
            continue
        git(top, "config", "--worktree", key, "--no-ff")


def worktree_entries(top: Path) -> list[tuple[Path, Optional[str]]]:
    """Every existing worktree `(path, branch_or_None)` belonging to this repository."""
    result = git(top, "worktree", "list", "--porcelain", "-z")
    if result.returncode != 0:
        return [(top, None)]
    entries: list[tuple[Path, Optional[str]]] = []
    current_path: Optional[Path] = None
    current_branch: Optional[str] = None

    def flush() -> None:
        if current_path is not None and current_path.is_dir():
            entries.append((current_path, current_branch))

    for field in result.stdout.split("\0"):
        if field.startswith("worktree "):
            flush()
            current_path = Path(field[len("worktree "):]).resolve()
            current_branch = None
        elif field.startswith("branch refs/heads/"):
            current_branch = field[len("branch refs/heads/"):]
        elif field == "":
            flush()
            current_path = None
            current_branch = None
    flush()
    return entries or [(top, None)]


def all_worktrees(top: Path) -> list[Path]:
    """Every existing worktree directory belonging to the same repository."""
    seen: list[Path] = []
    for path, _ in worktree_entries(top):
        if path not in seen:
            seen.append(path)
    return seen or [top]


def resolve_worktree(target: str, top: Optional[Path]) -> Optional[Path]:
    """Resolves |target| as a worktree directory path, a checked-out branch name,
    or a worktree folder basename under the current repository."""
    candidate = Path(target).expanduser()
    if candidate.is_dir():
        resolved = worktree_top(candidate)
        if resolved is not None:
            return resolved
    if top is None:
        return None
    entries = worktree_entries(top)
    for path, branch in entries:
        if branch == target:
            return path
    matches = [path for path, _ in entries if path.name == target]
    if len(matches) == 1:
        return matches[0]
    return None


def predates_the_hook(top: Path) -> Optional[str]:
    for rel in REQUIRED:
        if not (top / rel).is_file():
            return f"this worktree has no {rel}"
    if CURRENT_MARKER not in (top / ".githooks/pre-commit").read_text(encoding="utf-8", errors="replace"):
        return "this worktree still has the old pre-commit"
    # Present is not the same as working: a half-adopted set of scripts fails on an import. A hook
    # that crashes would refuse every commit, so run each tool once before trusting it.
    for words in TOOLS:
        result = subprocess.run([sys.executable, str(top / "tools/ours/cli.py"), *words, "--help"], cwd=top,
                                capture_output=True, text=True, env=gitdiff.git_env())
        if result.returncode != 0:
            return f"./ours {' '.join(words)} does not run here ({(result.stderr.strip().splitlines() or ['no message'])[-1]})"
    return None


def enable(top: Path, check_only: bool = False) -> tuple[str, str]:
    """(status, detail); status is enabled, already, unavailable or conflict."""
    current = hooks_path(top)
    if current == HOOKS_DIR:
        if not check_only and git(top, "config", "--bool", "--get",
                                  "extensions.worktreeConfig").stdout.strip() == "true":
            ensure_protected_no_ff(top)
        return "already", f"core.hooksPath is {HOOKS_DIR}"
    if current is not None:
        return "conflict", f"core.hooksPath is already {current!r}; leaving it alone"
    reason = predates_the_hook(top)
    if reason:
        return "unavailable", f"{reason}, so its git hooks stay off"
    if check_only:
        return "unavailable", "not enabled"
    steps = [("config", "extensions.worktreeConfig", "true"), ("config", "--worktree", "core.hooksPath", HOOKS_DIR)]
    for step in steps:
        result = git(top, *step)
        if result.returncode != 0:
            return "unavailable", f"git {' '.join(step)} failed: {result.stderr.strip()[:200]}"
    if hooks_path(top) != HOOKS_DIR:
        return "unavailable", "git accepted the settings but core.hooksPath did not take effect"
    ensure_protected_no_ff(top)
    return "enabled", f"core.hooksPath is now {HOOKS_DIR} in this worktree"


def claude_hook() -> int:
    """SessionStart: enable quietly, and say so only when something changed or needs a decision."""
    top = worktree_top(Path.cwd())
    if top is None:
        return 0
    status, detail = enable(top)
    if status == "enabled":
        print(json.dumps({"systemMessage": "Enabled this worktree's git hooks: pre-commit checks formatting and document "
                                           "layout on what you commit, and a fix that lands on the baseline closes its ticket "
                                           "(.githooks, ./ours setup hooks)."}))
    elif status == "conflict":
        print(json.dumps({"systemMessage": f"Git hooks not enabled: {detail}."}))
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("worktrees", nargs="*", metavar="WORKTREE",
                        help="worktree path, directory name, or checked-out branch (default: current)")
    parser.add_argument("--check", action="store_true", help="report only; exit 1 if the hooks are not enabled")
    parser.add_argument("--all-worktrees", action="store_true",
                        help="enable (or check) hooks in every ready worktree of this repository")
    parser.add_argument("--claude-hook", action="store_true", help="Claude Code SessionStart")
    args = parser.parse_args(argv)
    if args.claude_hook:
        if args.worktrees or args.all_worktrees:
            parser.error("--claude-hook does not take WORKTREE or --all-worktrees")
        return claude_hook()
    if args.all_worktrees and args.worktrees:
        parser.error("cannot combine --all-worktrees with explicit WORKTREE arguments")
    top = worktree_top(Path.cwd())
    if args.all_worktrees:
        if top is None:
            print("install_hooks: not in a git worktree", file=sys.stderr)
            return 1
        failed = False
        for wt in all_worktrees(top):
            status, detail = enable(wt, check_only=args.check)
            print(f"{wt}: {status}: {detail}")
            if status == "conflict" or (args.check and detail == "not enabled"):
                failed = True
        return 1 if failed else 0
    if args.worktrees:
        failed = False
        for target in args.worktrees:
            wt = resolve_worktree(target, top)
            if wt is None:
                print(f"install_hooks: not a worktree or checked-out branch: {target}", file=sys.stderr)
                failed = True
                continue
            status, detail = enable(wt, check_only=args.check)
            print(f"{wt}: {status}: {detail}")
            if status not in ("enabled", "already"):
                failed = True
        return 1 if failed else 0
    if top is None:
        print("install_hooks: not in a git worktree", file=sys.stderr)
        return 1
    status, detail = enable(top, check_only=args.check)
    print(f"{status}: {detail}")
    return 0 if status in ("enabled", "already") else 1

