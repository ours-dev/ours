#!/usr/bin/env python3
"""Manage git worktrees under .worktrees/ with shared build cache and hooks.

    ./ours wt                          list worktrees (with hooks and cache status)
    ./ours wt ls                       same as bare `./ours wt`
    ./ours wt new <branch> [start]     create worktree with prebuilt, ccache and hooks
    ./ours wt <branch> [start]         shorthand for `./ours wt new <branch> [start]`
    ./ours wt hooks [WORKTREE|--all-worktrees|--check]
                                       configure git hooks for specific or all worktrees
    ./ours wt rm <worktree> [--force]  remove a worktree

Every created worktree:
- copies uninitialized submodule contents from the project root;
- symlinks `prebuilt/` to the canonical `prebuilt/` directory (sharing clang,
  gn, ninja, qemu, and `prebuilt/ccache/ccache` across all worktrees);
- enables `.githooks` (including `--no-ff` on protected trunks) via
  `./ours setup hooks`;
- configures `out/bringup.x86` via `./ours build config bringup.x86`, wiring
  `compiler_launcher = "//prebuilt/ccache/ccache"` so compiles share the
  machine-wide ccache (`~/Library/Caches/ours-ccache`).
"""
from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

from ours.common.gitdiff import git_env
from ours.setup import hooks

DEFAULT_BUILD = "bringup.x86"
SUBCOMMANDS = ("ls", "list", "new", "hooks", "rm")


def git(*args: str, cwd: Path) -> str:
    return subprocess.run(["git", *args], cwd=cwd, check=True, capture_output=True,
                          text=True, env=git_env()).stdout


def project_root(cwd: Path) -> Path:
    """The worktree new worktrees hang under: the one this runs in, or, when
    it runs inside one of the .worktrees/ themselves, the one those hang
    under."""
    top = Path(git("rev-parse", "--show-toplevel", cwd=cwd).strip()).resolve()
    if top.parent.name == ".worktrees":
        return top.parent.parent
    return top


def submodule_paths(main: Path) -> list[str]:
    try:
        out = git("config", "-f", ".gitmodules", "--get-regexp", r"submodule\..*\.path", cwd=main)
    except subprocess.CalledProcessError:
        return []
    return [line.split(maxsplit=1)[1] for line in out.splitlines()]


def has_shared_cache(wt: Path) -> bool:
    args_gn = wt / "out" / DEFAULT_BUILD / "args.gn"
    if not args_gn.is_file():
        return False
    return "compiler_launcher" in args_gn.read_text(encoding="utf-8", errors="replace")


def list_worktrees(cwd: Path) -> int:
    top = hooks.worktree_top(cwd)
    if top is None:
        print("ours wt: not in a git repository", file=sys.stderr)
        return 1
    for path, branch in hooks.worktree_entries(top):
        hook_state = "hooks:on" if hooks.hooks_path(path) == hooks.HOOKS_DIR else "hooks:off"
        cache_state = "cache:on" if has_shared_cache(path) else "cache:off"
        name = branch or "(detached)"
        print(f"{name:<32} {hook_state:<9} {cache_state:<10} {path}")
    return 0


def create_worktree(branch: str, start: str, cwd: Path) -> int:
    main_wt = project_root(cwd)
    path = main_wt / ".worktrees" / branch.replace("/", "-")
    if path.exists():
        print(f"{path} exists already", file=sys.stderr)
        return 1
    path.parent.mkdir(exist_ok=True)

    exists = subprocess.run(
        ["git", "rev-parse", "--verify", "--quiet", f"refs/heads/{branch}"],
        cwd=main_wt, capture_output=True, env=git_env(),
    ).returncode == 0
    if exists:
        git("worktree", "add", str(path), branch, cwd=main_wt)
    else:
        git("worktree", "add", "-b", branch, str(path), start, cwd=main_wt)

    for sub in submodule_paths(main_wt):
        source = main_wt / sub
        if not source.is_dir() or not any(source.iterdir()):
            continue
        (path / sub).mkdir(parents=True, exist_ok=True)
        subprocess.run(["rsync", "-a", "--exclude", ".git", f"{source}/", f"{path / sub}/"],
                       check=True)

    # Link to the canonical prebuilt/ so nested worktrees share clang + ccache.
    prebuilt_src = (main_wt / "prebuilt").resolve()
    if prebuilt_src.is_dir() and not (path / "prebuilt").exists():
        (path / "prebuilt").symlink_to(prebuilt_src)

    subprocess.run([str(path / "ours"), "setup", "hooks"], cwd=path, check=True,
                   capture_output=True)

    if not (path / "prebuilt/ccache/ccache").is_file():
        print("note: prebuilt/ccache/ccache is absent; run `./ours setup ccache` to share "
              "compiled objects across worktrees", file=sys.stderr)

    conf = subprocess.run([str(path / "ours"), "build", "config", DEFAULT_BUILD], cwd=path,
                          stdout=subprocess.DEVNULL)
    if conf.returncode != 0:
        print(f"note: ./ours build config {DEFAULT_BUILD} failed in {path}; "
              f"out/{DEFAULT_BUILD} is not configured", file=sys.stderr)
    print(path)
    return 0


def remove_worktree(argv: list[str], cwd: Path) -> int:
    parser = argparse.ArgumentParser(prog="ours wt rm")
    parser.add_argument("target", help="worktree path, folder name, or checked-out branch")
    parser.add_argument("--force", "-f", action="store_true",
                        help="remove even if the worktree has local changes")
    args = parser.parse_args(argv)
    top = hooks.worktree_top(cwd)
    wt = hooks.resolve_worktree(args.target, top)
    if wt is None:
        print(f"ours wt rm: not a worktree or checked-out branch: {args.target}", file=sys.stderr)
        return 1
    cmd = ["git", "worktree", "remove", *(["--force"] if args.force else []), str(wt)]
    done = subprocess.run(cmd, cwd=top or cwd, env=git_env())
    return done.returncode


def main(argv: list[str]) -> int:
    if not argv or argv[0] in ("ls", "list"):
        return list_worktrees(Path.cwd())
    if argv[0] in ("-h", "--help"):
        print(__doc__.strip())
        return 0
    if argv[0] == "hooks":
        return hooks.main(argv[1:])
    if argv[0] == "rm":
        return remove_worktree(argv[1:], Path.cwd())
    if argv[0] == "new":
        rest = argv[1:]
        if len(rest) not in (1, 2) or rest[0] in ("-h", "--help"):
            print("usage: ours wt new <branch> [<start-point>]", file=sys.stderr)
            return 2 if rest and rest[0] not in ("-h", "--help") else 0
        return create_worktree(rest[0], rest[1] if len(rest) == 2 else "HEAD", Path.cwd())
    if len(argv) in (1, 2) and not argv[0].startswith("-"):
        return create_worktree(argv[0], argv[1] if len(argv) == 2 else "HEAD", Path.cwd())
    print(__doc__.strip(), file=sys.stderr)
    return 2
