"""Module-scoped test selection from build/test_scopes.json
(.agents/tasks/scoped-verify/DESIGN.md).

Two verification tiers:
  1. Task-level (integration=False, default for local `./ours test` and
     `./ours commit`):
     - pure host test/cli/fuzz files (`host_only_paths` or `*/test|tests|cli|fuzz/`
       outside `kernel/tests/`): no QEMU boots, no ktest, only matching host
       tests;
     - `kernel/tests/*.cpp`: `dbg` boot only, only that file's suites, no host
       tests;
     - internal kernel `.cpp` files matching fine-grained `modules` entries in
       `build/test_scopes.json`: `dbg` boot only, only that module's focused
       suites, and only host tests matching that module's package prefixes;
     - headers (`.hpp`/`.h`), `BUILD.gn`, userspace files, or unmapped paths:
       widen to subsystem `scopes` (or `userspace-only` / `smoke`) with both
       `dbg` and `rel` boots and full host tests.
  2. Batch/integration (integration=True, e.g. `./ours commit --base develop`
     or `./ours test --integration`):
     - always uses subsystem `scopes`, both `dbg` and `rel` boots, and full
       host tests so a batch landing on `develop` runs a complete gate.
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
HOST_ONLY_SEGMENTS = frozenset({"test", "tests", "cli", "fuzz"})
STRIP_OWNER_SEGMENTS = frozenset({"src", "include", "test", "tests", "cli", "fuzz"})
ALL_BOOTS = ("dbg", "rel")


class ScopeError(Exception):
    pass


@dataclasses.dataclass(frozen=True)
class Scope:
    name: str
    paths: tuple[str, ...]
    suites: tuple[str, ...]


@dataclasses.dataclass(frozen=True)
class ModuleScope:
    name: str
    paths: tuple[str, ...]
    suites: tuple[str, ...]
    host_prefixes: tuple[str, ...] = ()


@dataclasses.dataclass(frozen=True)
class Scopes:
    smoke: tuple[str, ...]
    userspace_only_paths: tuple[str, ...]
    scopes: tuple[Scope, ...]
    modules: tuple[ModuleScope, ...] = ()
    host_only_paths: tuple[str, ...] = ()


@dataclasses.dataclass(frozen=True)
class KtestPlan:
    mode: str  # "none", "suites", or "all"
    suites: tuple[str, ...]
    reasons: tuple[str, ...]
    boots: tuple[str, ...] = ALL_BOOTS
    # None = all host tests; () = skip host tests; non-empty = label prefixes.
    host_prefixes: tuple[str, ...] | None = None


def _matches(path: str, entry: str) -> bool:
    if entry.endswith("/"):
        return path.startswith(entry) or path == entry[:-1]
    return path == entry


def is_internal_source(path: str) -> bool:
    """Whether |path| is a private C/C++ translation unit (not a header or build file)."""
    return path.endswith(SOURCE_SUFFIXES)


def is_host_only_path(path: str, declared: Scopes) -> bool:
    """Whether |path| belongs exclusively to host-run tests, CLIs, or fuzzers."""
    if any(_matches(path, entry) for entry in declared.host_only_paths):
        return True
    if path.startswith(KERNEL_TESTS_DIR):
        return False
    if path.startswith(("kernel/", "system/")):
        parts = Path(path).parts[:-1]
        return any(part in HOST_ONLY_SEGMENTS for part in parts)
    return False


def owner_gn_prefix(path: str) -> str:
    """Best-effort GN label prefix (`//dir/`) for the library/module owning |path|."""
    parts = list(Path(path).parts[:-1])
    while parts and parts[-1] in STRIP_OWNER_SEGMENTS:
        parts.pop()
    if not parts:
        return "//"
    return f"//{'/'.join(parts)}/"


def filter_host_tests(
    all_tests: list[tuple[str, str]],
    prefixes: tuple[str, ...] | None,
) -> list[tuple[str, str]]:
    """Filters `(label, binary)` host tests by GN label prefixes."""
    if prefixes is None:
        return all_tests
    if not prefixes:
        return []
    matched: list[tuple[str, str]] = []
    for label, binary in all_tests:
        pkg = label.split(":", 1)[0]
        if any(
            label.startswith(prefix) or pkg == prefix.rstrip("/")
            for prefix in prefixes
        ):
            matched.append((label, binary))
    return matched


def load(root: Path) -> Scopes:
    raw = json.loads((root / FILE).read_text())
    smoke = tuple(raw.get("smoke", ()))
    if not smoke:
        raise ScopeError(f"{FILE}: smoke must name at least one suite")
    userspace = tuple(raw.get("userspace_only_paths", ()))
    host_only = tuple(raw.get("host_only_paths", ()))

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

    seen_mods: set[str] = set()
    modules: list[ModuleScope] = []
    for entry in raw.get("modules", ()):
        name = entry.get("name", "")
        if not name or name in seen_mods:
            raise ScopeError(f"{FILE}: missing or duplicate module name {name!r}")
        paths = tuple(entry.get("paths", ()))
        suites = tuple(entry.get("suites", ()))
        host_prefixes = tuple(entry.get("host_prefixes", ()))
        if not paths:
            raise ScopeError(f"{FILE}: module {name!r} declares no paths")
        if not suites and not host_prefixes:
            raise ScopeError(f"{FILE}: module {name!r} declares neither suites nor host_prefixes")
        seen_mods.add(name)
        modules.append(ModuleScope(name, paths, suites, host_prefixes))

    return Scopes(smoke, userspace, tuple(found), tuple(modules), host_only)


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


def resolve(
    root: Path,
    boot_paths: list[str],
    declared: Scopes | None = None,
    *,
    integration: bool = False,
) -> KtestPlan:
    """Resolves |boot_paths| (paths requiring verification) to a KtestPlan."""
    if not boot_paths:
        return KtestPlan("none", (), ())
    declared = declared or load(root)
    suites: set[str] = set()
    reasons: list[str] = []
    boots_needed: set[str] = set()
    host_prefixes: set[str] | None = set() if not integration else None

    def add_reason(label: str) -> None:
        if label not in reasons:
            reasons.append(label)

    def require_full_gate() -> None:
        nonlocal host_prefixes
        boots_needed.update(ALL_BOOTS)
        host_prefixes = None

    for path in boot_paths:
        # 1. Pure host tests, CLIs, and fuzzers (task mode: zero QEMU boots).
        if not integration and is_host_only_path(path, declared):
            add_reason("host-only")
            if host_prefixes is not None:
                host_prefixes.add(owner_gn_prefix(path))
            continue

        # 2. In-kernel KTEST source or test helper header.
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
                if integration:
                    require_full_gate()
                else:
                    boots_needed.add("dbg")
            else:
                suites.update(declared.smoke)
                add_reason("smoke")
                require_full_gate()
            continue

        # 3. Fine-grained module match for internal .cpp edits (task mode only).
        if not integration and declared.modules and is_internal_source(path):
            matched_mods = [
                mod for mod in declared.modules
                if any(_matches(path, entry) for entry in mod.paths)
            ]
            if matched_mods:
                for mod in matched_mods:
                    suites.update(mod.suites)
                    add_reason(f"mod:{mod.name}")
                    if mod.suites:
                        boots_needed.add("dbg")
                    if host_prefixes is not None:
                        if mod.host_prefixes:
                            host_prefixes.update(mod.host_prefixes)
                        else:
                            host_prefixes.add(owner_gn_prefix(path))
                continue

        # 4. Subsystem scope match (headers, BUILD.gn, integration mode, or unmodularized files).
        matched = [
            scope for scope in declared.scopes
            if any(_matches(path, entry) for entry in scope.paths)
        ]
        if matched:
            for scope in matched:
                suites.update(scope.suites)
                add_reason(scope.name)
            require_full_gate()
            continue

        # 5. Userspace-only paths (need boots + host tests, no kernel tests).
        if any(_matches(path, entry) for entry in declared.userspace_only_paths):
            boots_needed.update(ALL_BOOTS)
            if host_prefixes is not None:
                host_prefixes.add(owner_gn_prefix(path))
            continue

        # 6. Foundational or unmapped file: smoke + full gate.
        suites.update(declared.smoke)
        add_reason("smoke")
        require_full_gate()

    ordered_boots = tuple(tag for tag in ALL_BOOTS if tag in boots_needed)
    ordered_host = None if host_prefixes is None else tuple(sorted(host_prefixes))

    if not suites:
        if not ordered_boots and reasons == ["host-only"]:
            return KtestPlan("none", (), ("host-only",), boots=(), host_prefixes=ordered_host)
        return KtestPlan(
            "none",
            (),
            ("userspace-only",),
            boots=ordered_boots or ALL_BOOTS,
            host_prefixes=ordered_host,
        )
    return KtestPlan(
        "suites",
        tuple(sorted(suites)),
        tuple(reasons),
        boots=ordered_boots or ALL_BOOTS,
        host_prefixes=ordered_host,
    )
