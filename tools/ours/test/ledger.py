"""The passes of the whole check, by what they were made over, so that
`./ours commit` does not make one twice
(.agents/tasks/tiered-verify/DESIGN.md).

A record is one file named by its key, in a directory the whole machine shares:
a tree verified in one worktree is the same tree in another.
"""
from __future__ import annotations

import datetime
import hashlib
import json
import os
import subprocess
from collections.abc import Mapping
from pathlib import Path

from ours.test import plan

# The variables that change the machine `./ours qemu` makes, or what it boots.
MACHINE_ENV = ("SMP", "MEM", "NUMA", "MEMLESS", "SLIT", "CPU", "IMAGE", "SHIM", "REBOOT")
# What a disk holds is not known here, so a run with one is not remembered.
DISK_ENV = ("DISK", "NVME_DISK")


def directory() -> Path:
    return Path(os.environ.get("OURS_VERIFIED_DIR")
                or Path.home() / "Library/Caches/ours-verified")


def walked(root: Path, top: str) -> list[str]:
    """Every file under a submodule's directory. Git does not look into one
    that is not initialised, and unversioned work lives in those."""
    found = []
    for folder, folders, files in os.walk(root / top):
        folders[:] = [name for name in folders if name != ".git"]
        links = [name for name in folders if os.path.islink(os.path.join(folder, name))]
        found += [os.path.relpath(os.path.join(folder, name), root)
                  for name in [*files, *links] if name != ".git"]
    return found


def digest(root: Path, documents: bool = False) -> str | None:
    """The content of every file a boot could depend on, as the working tree
    has it, or with |documents| of every file: the tools' tests read those
    too. None outside a git checkout."""
    try:
        staged = plan.git(root, "ls-files", "-z", "--stage")
        paths = set(plan.git(root, "ls-files", "-z", "--others", "--exclude-standard"))
    except (subprocess.CalledProcessError, OSError):
        return None
    for entry in staged:
        info, path = entry.split("\t", 1)
        paths.update(walked(root, path) if info.startswith("160000") else (path,))
    total = hashlib.sha256()
    for path in sorted(paths):
        if not documents and plan.BOOT not in plan.needs(path):
            continue
        file = root / path
        if file.is_symlink():
            what = f"link {os.readlink(file)}"
        elif file.is_file():
            executable = bool(file.stat().st_mode & 0o111)
            what = f"{int(executable)} {hashlib.sha256(file.read_bytes()).hexdigest()}"
        else:
            continue  # deleted: its name is missing from the total
        total.update(f"{path}\0{what}\0".encode(errors="surrogateescape"))
    return total.hexdigest()


def key(content: str | None, root: Path, out: Path, env: Mapping[str, str]) -> str | None:
    """What a run over |content| with the build of |out| on the machine |env|
    shapes is remembered by, or None if it cannot be."""
    if content is None or any(env.get(name) for name in DISK_ENV):
        return None
    try:
        # It names tools by their path inside the checkout it was written in.
        arguments = (out / "args.gn").read_bytes().replace(os.fsencode(root), b"/")
    except OSError:
        return None
    machine = {name: env[name] for name in MACHINE_ENV if env.get(name)}
    described = json.dumps([content, hashlib.sha256(arguments).hexdigest(), machine],
                           sort_keys=True)
    return hashlib.sha256(described.encode()).hexdigest()


def read(name: str) -> dict | None:
    try:
        return json.loads((directory() / f"{name}.json").read_text())
    except (OSError, ValueError):
        return None


def covered(name: str | None, skipped: list[str]) -> dict | None:
    """The record of a pass that ran everything a run leaving out |skipped|
    would."""
    record_ = read(name) if name else None
    return record_ if record_ and set(record_["skipped"]) <= set(skipped) else None


def record(name: str | None, skipped: list[str], root: Path) -> None:
    """Remembers a pass that left out the kernel tests |skipped|, unless one
    that left out no more is remembered already."""
    if name is None or covered(name, skipped):
        return
    directory().mkdir(parents=True, exist_ok=True)
    partial = directory() / f"{name}.{os.getpid()}"
    partial.write_text(json.dumps({"skipped": sorted(skipped), "root": str(root),
                                   "when": datetime.datetime.now().isoformat(" ", "minutes")}))
    os.replace(partial, directory() / f"{name}.json")
