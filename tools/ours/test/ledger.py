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
from collections.abc import Mapping, Sequence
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


def covered_plan(name: str | None, mode: str, suites: Sequence[str] = ()) -> dict | None:
    """Whether a tree-level pass under |name| covers running |mode| ('none',
    'suites', or 'all') with |suites|."""
    prior = read(name) if name else None
    if not prior:
        return None
    if prior.get("all") or ("skipped" in prior and not prior["skipped"]):
        return prior
    if mode == "all":
        return None
    if mode == "none":
        return prior if ("mode" in prior or "suites" in prior) else None
    done = set(prior.get("suites", ()))
    return prior if set(suites) <= done else None


def record_plan(name: str | None, mode: str, suites: Sequence[str], root: Path) -> None:
    """Remembers a tree-level pass for |mode| ('none', 'suites', 'all') and
    |suites|, merging suites monotonically without downgrading an 'all' pass."""
    if name is None:
        return
    prior = read(name)
    if prior and (prior.get("all") or ("skipped" in prior and not prior["skipped"])):
        return
    if mode == "all":
        _write(name, {"mode": "all", "all": True, "suites": [], "root": str(root), "when": _now()})
        return
    prev_suites = set(prior.get("suites", ())) if prior else set()
    merged = sorted(prev_suites | (set(suites) if mode == "suites" else set()))
    final_mode = "suites" if merged else "none"
    _write(name, {"mode": final_mode, "all": False, "suites": merged,
                  "root": str(root), "when": _now()})


def _now() -> str:
    return datetime.datetime.now().isoformat(" ", "minutes")


def _write(name: str, payload: dict) -> None:
    directory().mkdir(parents=True, exist_ok=True)
    partial = directory() / f"{name}.{os.getpid()}"
    partial.write_text(json.dumps(payload))
    os.replace(partial, directory() / f"{name}.json")


def artifact_key(kind: str, files: Sequence[Path], env: Mapping[str, str]) -> str | None:
    """Key for a boot or ktest pass over the exact bytes of |files| and the
    machine environment |env|. None when a disk is attached or a file is absent."""
    if any(env.get(name) for name in DISK_ENV):
        return None
    digests = []
    for path in files:
        if not isinstance(path, Path):
            return None
        try:
            digests.append([path.name, hashlib.sha256(path.read_bytes()).hexdigest()])
        except OSError:
            return None
    machine = {name: env[name] for name in MACHINE_ENV if env.get(name)}
    described = json.dumps([kind, digests, machine], sort_keys=True)
    return f"artifact-{kind}-{hashlib.sha256(described.encode()).hexdigest()}"


def boot_passed(name: str | None) -> dict | None:
    return read(name) if name else None


def record_boot(name: str | None, root: Path) -> None:
    if name is None or boot_passed(name):
        return
    _write(name, {"kind": "boot", "root": str(root), "when": _now()})


def ktest_missing(name: str | None, suites: Sequence[str] | None) -> list[str] | None:
    """Which entries of |suites| have not yet passed under artifact key |name|.
    Returns [] when already covered, None when |suites| is None (full run) and
    no full pass is recorded."""
    prior = read(name) if name else None
    if prior and prior.get("all"):
        return []
    if suites is None:
        return None
    done = set(prior.get("suites", ())) if prior else set()
    return [suite for suite in suites if suite not in done]


def record_ktest(name: str | None, suites: Sequence[str] | None, root: Path) -> None:
    """Records a ktest pass for |suites| (or all suites when None) under |name|."""
    if name is None:
        return
    prior = read(name)
    if prior and prior.get("all"):
        return
    if suites is None:
        _write(name, {"all": True, "root": str(root), "when": _now()})
        return
    merged = sorted(set(prior.get("suites", ())) | set(suites)) if prior else sorted(set(suites))
    _write(name, {"all": False, "suites": merged, "root": str(root), "when": _now()})


def tree_key(tree_oid: str | None) -> str | None:
    return f"tree-{tree_oid}" if tree_oid else None


def record_tree(
    tree_oid: str | None,
    mode: str | None,
    suites: Sequence[str],
    root: Path,
    *,
    tools_ok: bool = False,
) -> None:
    """Records a verified pass for an exact git tree OID across worktrees.

    Used by `./ours merge-check` and `.githooks/pre-merge-commit` to enforce
    that code/tool changes passed verification before merging into protected
    trunks (`develop`, `main`, `baseline/*`).
    """
    name = tree_key(tree_oid)
    if name is None:
        return
    prior = read(name) or {}
    has_tools = bool(prior.get("tools_ok") or tools_ok)
    if mode is None:
        _write(name, {
            "mode": prior.get("mode"),
            "all": bool(prior.get("all")),
            "suites": list(prior.get("suites", ())),
            "tools_ok": has_tools,
            "root": str(root),
            "when": _now(),
        })
        return
    if prior.get("all") or mode == "all":
        _write(name, {
            "mode": "all",
            "all": True,
            "suites": [],
            "tools_ok": has_tools,
            "root": str(root),
            "when": _now(),
        })
        return
    prev_suites = set(prior.get("suites", ()))
    merged = sorted(prev_suites | (set(suites) if mode == "suites" else set()))
    final_mode = "suites" if merged else "none"
    _write(name, {
        "mode": final_mode,
        "all": False,
        "suites": merged,
        "tools_ok": has_tools,
        "root": str(root),
        "when": _now(),
    })


def tree_covered(tree_oid: str | None, mode: str, suites: Sequence[str] = ()) -> dict | None:
    """Whether git tree |tree_oid| has a recorded full-boot verification pass
    covering |mode| ('none', 'suites', 'all') and |suites|."""
    prior = read(tree_key(tree_oid)) if tree_oid else None
    if not prior or prior.get("mode") is None:
        return None
    if prior.get("all"):
        return prior
    if mode == "all":
        return None
    if mode == "none":
        return prior
    done = set(prior.get("suites", ()))
    return prior if set(suites) <= done else None


def tree_tools_passed(tree_oid: str | None) -> dict | None:
    """Whether git tree |tree_oid| has a recorded tool-tests pass."""
    prior = read(tree_key(tree_oid)) if tree_oid else None
    return prior if prior and prior.get("tools_ok") else None
