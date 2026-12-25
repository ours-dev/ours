"""Module-scoped ktest selection from build/test_scopes.json
(.agents/tasks/scoped-verify/DESIGN.md).

Maps boot-relevant changed paths to the kernel test suites that cover them:
  - userspace-only paths: no kernel tests;
  - kernel/tests/*.cpp (or helper *.hpp included by them): those suites;
  - subsystem paths matching scopes in build/test_scopes.json: union of suites;
  - anything else (foundational kernel code, shared libs, build files): smoke.
"""
from __future__ import annotations

import dataclasses
import json
import re
from pathlib import Path

FILE = "build/test_scopes.json"
KERNEL_TESTS_DIR = "kernel/tests/"
SOURCE_SUFFIXES = (".c", ".cc", ".cpp", ".cxx")
HEADER_SUFFIXES = (".h", ".hh", ".hpp", ".hxx", ".inc")
SUITE = re.compile(r"^\s*KTEST(?:_F|_P|_T|_F_P)?\(\s*(\w+)\s*,", re.M)


class ScopeError(Exception):
    pass


@dataclasses.dataclass(frozen=True)
class Scope:
    name: str
    paths: tuple[str, ...]
    suites: tuple[str, ...]


@dataclasses.dataclass(frozen=True)
class Scopes:
    smoke: tuple[str, ...]
    userspace_only_paths: tuple[str, ...]
    scopes: tuple[Scope, ...]


@dataclasses.dataclass(frozen=True)
class KtestPlan:
    mode: str  # "none", "suites", or "all"
    suites: tuple[str, ...]
    reasons: tuple[str, ...]


def _matches(path: str, entry: str) -> bool:
    if entry.endswith("/"):
        return path.startswith(entry) or path == entry[:-1]
    return path == entry


def load(root: Path) -> Scopes:
    raw = json.loads((root / FILE).read_text())
    smoke = tuple(raw.get("smoke", ()))
    if not smoke:
        raise ScopeError(f"{FILE}: smoke must name at least one suite")
    userspace = tuple(raw.get("userspace_only_paths", ()))
    seen: set[str] = set()
    found: list[Scope] = []
    for entry in raw.get("scopes", ()):
        name = entry.get("name", "")
        if not name or name in seen:
            raise ScopeError(f"{FILE}: missing or duplicate scope name {name!r}")
        paths = tuple(entry.get("paths", ()))
        suites = tuple(entry.get("suites", ()))
        if not paths:
            raise ScopeError(f"{FILE}: scope {name!r} declares no paths")
        if not suites:
            raise ScopeError(f"{FILE}: scope {name!r} declares no suites")
        seen.add(name)
        found.append(Scope(name, paths, suites))
    return Scopes(smoke, userspace, tuple(found))


def smoke_plan(declared: Scopes) -> KtestPlan:
    return KtestPlan("suites", tuple(sorted(set(declared.smoke))), ("smoke",))


def _suites_in_file(path: Path) -> list[str]:
    if not path.is_file():
        return []
    return list(dict.fromkeys(SUITE.findall(path.read_text(errors="ignore"))))


def _suites_including_header(root: Path, header_name: str) -> list[str]:
    tests_dir = root / KERNEL_TESTS_DIR
    if not tests_dir.is_dir():
        return []
    include = re.compile(rf'^\s*#\s*include\s*[<"](?:[^>"]*/)?{re.escape(header_name)}[>"]', re.M)
    found: list[str] = []
    for source in sorted(tests_dir.iterdir()):
        if not source.is_file() or not source.name.endswith(SOURCE_SUFFIXES):
            continue
        text = source.read_text(errors="ignore")
        if include.search(text):
            for suite in SUITE.findall(text):
                if suite not in found:
                    found.append(suite)
    return found


def resolve(root: Path, boot_paths: list[str], declared: Scopes | None = None) -> KtestPlan:
    """Resolves |boot_paths| (paths requiring boot verification) to a KtestPlan."""
    if not boot_paths:
        return KtestPlan("none", (), ())
    declared = declared or load(root)
    suites: set[str] = set()
    reasons: list[str] = []

    def add_reason(label: str) -> None:
        if label not in reasons:
            reasons.append(label)

    for path in boot_paths:
        if path.startswith(KERNEL_TESTS_DIR):
            if path.endswith(SOURCE_SUFFIXES):
                found = _suites_in_file(root / path)
            elif path.endswith(HEADER_SUFFIXES):
                found = _suites_including_header(root, Path(path).name)
            else:
                found = []
            if found:
                suites.update(found)
                for suite in sorted(found):
                    add_reason(f"test:{suite}")
            else:
                suites.update(declared.smoke)
                add_reason("smoke")
            continue

        matched = [scope for scope in declared.scopes
                   if any(_matches(path, entry) for entry in scope.paths)]
        if matched:
            for scope in matched:
                suites.update(scope.suites)
                add_reason(scope.name)
            continue

        if any(_matches(path, entry) for entry in declared.userspace_only_paths):
            continue

        suites.update(declared.smoke)
        add_reason("smoke")

    if not suites:
        return KtestPlan("none", (), ("userspace-only",))
    return KtestPlan("suites", tuple(sorted(suites)), tuple(reasons))
