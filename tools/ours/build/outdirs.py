"""`./ours out`: the build directories of every worktree, and what they take.

    ./ours out [--all]                    size, age and state, largest first
    ./ours out rm DIR... [--yes]          delete those
    ./ours out rm --older-than DAYS [--yes]
                                          delete what was not built for so long

A build directory is one directly under a worktree's out/ that holds args.gn.
What else is there (logs, images, measurements) is shown and never removed.
`rm` only says what it would delete until --yes is given, and keeps a directory
in use: one a process works in, or an emulator boots from.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

from ours import ROOT
from ours.emu import instances as emu_instances

WRITTEN = ("args.gn", ".ninja_log", ".ninja_deps")  # what GN and ninja write
SHOWN = 15                 # directories listed without --all
WORTH_NAMING = 100 * 1024  # kilobytes; smaller other entries are only counted


def worktrees(root: Path) -> list[Path]:
    """Every worktree of the repository |root| is one of."""
    listing = subprocess.run(["git", "-C", str(root), "worktree", "list", "--porcelain"],
                             check=True, capture_output=True, text=True).stdout
    return [Path(line.split(" ", 1)[1]).resolve() for line in listing.splitlines()
            if line.startswith("worktree ")]


def scan(trees: list[Path]) -> tuple[list[Path], list[Path]]:
    """The build directories under the trees' out/, and what else is there."""
    builds: list[Path] = []
    others: list[Path] = []
    for tree in trees:
        out = tree / "out"
        if not out.is_dir() or out.is_symlink():
            continue
        for child in sorted(out.iterdir()):
            built = child.is_dir() and not child.is_symlink() and (child / "args.gn").is_file()
            (builds if built else others).append(child)
    return builds, others


def kilobytes(path: Path) -> int:
    done = subprocess.run(["du", "-skx", str(path)], capture_output=True, text=True)
    return int(done.stdout.split()[0]) if done.stdout else 0


def measure(paths: list[Path]) -> dict[Path, int]:
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        return dict(zip(paths, pool.map(kilobytes, paths)))


def size(kilos: int) -> str:
    return f"{kilos / 2**20:.1f}G" if kilos >= 2**20 else f"{kilos / 2**10:.0f}M"


def days_since_built(directory: Path) -> int:
    written = max((directory / name).stat().st_mtime for name in WRITTEN if (directory / name).is_file())
    return int((time.time() - written) // 86400)


def in_use(builds: list[Path]) -> set[Path]:
    """Those a process of this user works in, as ninja and the host tests do,
    or a running emulator boots an image of."""
    done = subprocess.run(["lsof", "-w", "-d", "cwd", "-Fn"], capture_output=True, text=True)
    busy = [Path(line[1:]) for line in done.stdout.splitlines() if line.startswith("n")]
    if not busy:
        raise RuntimeError("lsof saw no process, not even this one: cannot tell what is in use")
    busy += [Path(i["tree"]) / i["image"] for i in emu_instances.instances() if i.get("image")]
    busy = [path.resolve() for path in busy]
    return {d for d in builds if any(d == path or d in path.parents for path in busy)}


def label(path: Path) -> str:
    """|path| as `rm` takes it back: from here, or else from home."""
    for base, prefix in ((Path.cwd(), ""), (Path.home(), "~/")):
        if base in path.parents:
            return prefix + str(path.relative_to(base))
    return str(path)


def listing(everything: bool) -> int:
    builds, others = scan(worktrees(ROOT))
    print(f"measuring {len(builds)} build directories...", file=sys.stderr)
    sizes = measure(builds + others)
    ages = {d: days_since_built(d) for d in builds}
    busy = in_use(builds)

    def total(paths: list[Path]) -> str:
        return size(sum(sizes[p] for p in paths))

    ordered = sorted(builds, key=lambda d: -sizes[d])
    shown = ordered if everything else ordered[:SHOWN]
    print(f"{'size':>7} {'built':>6}          directory")
    for d in shown:
        print(f"{size(sizes[d]):>7} {ages[d]:>5}d  {'in use' if d in busy else '':<6}  {label(d)}")
    if rest := ordered[len(shown):]:
        print(f"... {len(rest)} smaller ones, {total(rest)}; --all lists them")
    print(f"{len(builds)} build directories, {total(builds)}")
    for days in (7, 14, 30):
        old = [d for d in builds if ages[d] >= days and d not in busy]
        print(f"  not built for {days:>2}+ days: {len(old):>3}, {total(old)}")
    if others:
        print("\nnot build directories, never removed by this command:")
        named = sorted((p for p in others if sizes[p] >= WORTH_NAMING), key=lambda p: -sizes[p])
        for path in named:
            print(f"{size(sizes[path]):>7}  {label(path)}")
        if small := [p for p in others if p not in named]:
            print(f"... and {len(small)} smaller, {total(small)}")
    return 0


def remove(names: list[str], older_than: int | None, yes: bool) -> int:
    builds, _ = scan(worktrees(ROOT))
    busy = in_use(builds)
    if older_than is not None:
        chosen = [d for d in builds if days_since_built(d) >= older_than and d not in busy]
    else:
        chosen = []
        for name in names:
            directory = (Path.cwd() / Path(name).expanduser()).resolve()
            why = ("is not a build directory" if directory not in builds
                   else "is in use" if directory in busy else None)
            if why:
                print(f"out: {name} {why}; nothing deleted", file=sys.stderr)
                return 1
            chosen.append(directory)
        chosen = list(dict.fromkeys(chosen))
    sizes = measure(chosen)
    for directory in sorted(chosen, key=lambda d: -sizes[d]):
        print(f"{size(sizes[directory]):>7}  {label(directory)}")
    what = f"{len(chosen)} build directories, {size(sum(sizes.values()))}"
    if not yes:
        print(f"would delete {what}; nothing deleted, add --yes to delete them")
        return 0
    for directory in chosen:
        shutil.rmtree(directory)
    print(f"deleted {what}")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(prog="ours out", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--all", action="store_true", help="list every build directory")
    commands = parser.add_subparsers(dest="command")
    removing = commands.add_parser("rm", help="delete build directories")
    removing.add_argument("names", nargs="*", metavar="DIR")
    removing.add_argument("--older-than", type=int, metavar="DAYS",
                          help="those not built for this many days, in every worktree")
    removing.add_argument("--yes", action="store_true", help="delete; without it, only say what")
    args = parser.parse_args(argv)
    if args.command != "rm":
        return listing(args.all)
    if bool(args.names) == (args.older_than is not None):
        parser.error("rm takes directories or --older-than, one of the two")
    return remove(args.names, args.older_than, args.yes)
