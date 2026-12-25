#!/usr/bin/env python3
"""Which tests the names given to `./ours test` mean.

A name that starts with "//" is a host test program, by its GN label without
the toolchain. Any other name is `Suite.Case`, looked for among the kernel's
tests and among the cases of the host programs written against gtest; a host
program with a main of its own has no cases and is named by label only. In
both, `*` stands for any run of characters and `?` for one, and a case name
also means every value of a parameterized test (`Suite.Case/0`, ...).

Used by the `ours-verify` skill's `./ours test`, which builds and runs them.
"""
from __future__ import annotations

import concurrent.futures
import dataclasses
import re
import subprocess
from pathlib import Path

from ours.test import host as host_tests
from ours.test.console import line_capacity

GTEST = "//vendor/googletest:gtest"
# The dbg image's kernel, the one that links the tests.
KERNEL_ELF = "kernel_x86.dbg.1/obj/kernel/products/bin/vmours.with-tests"
# One symbol holds a test's record, or the records of all values of a
# parameterized one. A suite has no "_"; a case may. A death test's symbol ends
# in _DeathTest and is not run by name.
RECORD = re.compile(r"^[0-9a-f]+ ([0-9a-f]+) \S (?:.*::)?([A-Za-z0-9]+)_(\w+)_Test::(records?)$", re.M)
LISTED_SUITE = re.compile(r"(\S+\.)(\s+#.*)?")

# A Program is (label, file relative to out, arguments).


@dataclasses.dataclass
class Selection:
    programs: list  # of Program: the host programs to run
    commands: list[str]  # the `ktest sel=` lines to type
    expected: int  # how many kernel tests those lines run
    summary: list[str]  # what each name matched
    unmatched: list[str]  # names that matched nothing
    suites: set[str]

    def hint(self, name: str) -> str:
        if name in self.suites:
            return f" (a test is named Suite.Case: try '{name}.*')"
        return ""


def glob(pattern: str, name: str) -> bool:
    """As ktest and gtest match a filter: the whole name, `*` and `?` only."""
    expression = re.escape(pattern).replace(r"\*", ".*").replace(r"\?", ".")
    return re.fullmatch(expression, name) is not None


def patterns_for(name: str, tests: list[str]) -> tuple[list[str], list[str]]:
    """The filter patterns |name| needs among |tests|, and the tests they match."""
    patterns, matched = [], []
    for pattern in (name, name + "/*"):
        found = [test for test in tests if glob(pattern, test) and test not in matched]
        if found:
            patterns.append(pattern)
            matched += found
    return patterns, matched


def ktest_lines(patterns: list[str], limit: int) -> list[list[str]]:
    """|patterns| packed into as few `ktest sel=` lines of |limit| characters
    as they go into in order."""
    groups: list[list[str]] = []
    for pattern in patterns:
        if groups and len("ktest sel=" + ":".join(groups[-1] + [pattern])) <= limit:
            groups[-1].append(pattern)
        else:
            groups.append([pattern])
    return groups


def all_but(skip: list[str], kernel: list[str], limit: int) -> tuple[list[str], int]:
    """The `ktest sel=` lines of |limit| characters that run every test of
    |kernel| but those |skip| names, and how many they run. The shell takes one
    short line and an exclusion cannot be split over two, so what runs is named:
    a suite none of which is left out as `Suite.*`."""
    left = [test for test in kernel
            if not any(glob(name, test) or glob(name + "/*", test) for name in skip)]
    partial = {test.split(".")[0] for test in kernel if test not in left}
    patterns = [test if (suite := test.split(".")[0]) in partial else f"{suite}.*" for test in left]
    groups = ktest_lines(list(dict.fromkeys(patterns)), limit)
    return ["ktest sel=" + ":".join(group) for group in groups], len(left)


def only_suites(wanted: list[str], skip: list[str], kernel: list[str],
                limit: int) -> tuple[list[str], int]:
    """The `ktest sel=` lines of |limit| characters that run the tests matching
    |wanted| (bare suite names like 'Port' or patterns like 'Port.Case*') minus
    |skip|, and how many they run."""
    wanted_patterns = [name if "." in name else f"{name}.*" for name in wanted]
    selected = [
        test for test in kernel
        if any(glob(pat, test) or glob(pat + "/*", test) for pat in wanted_patterns)
        and not any(glob(name, test) or glob(name + "/*", test) for name in skip)
    ]
    if not selected:
        return [], 0
    selected_set = set(selected)
    partial = {test.split(".")[0] for test in kernel if test not in selected_set}
    patterns = [test if (suite := test.split(".")[0]) in partial else f"{suite}.*"
                for test in selected]
    groups = ktest_lines(list(dict.fromkeys(patterns)), limit)
    return ["ktest sel=" + ":".join(group) for group in groups], len(selected)


def select(names: list[str], host: list[tuple[str, str]], cases: dict[str, list[str]],
           kernel: list[str], line_limit: int | None = None) -> Selection:
    """What |names| mean among the host programs |host| (label, file), the
    gtest cases of each, and the kernel's tests."""
    whole: set[str] = set()
    filters: dict[str, list[str]] = {}
    kernel_patterns: list[str] = []
    summary, unmatched = [], []
    for name in names:
        if name.startswith("//"):
            labels = [label for label, _ in host if glob(name, label.split("(")[0])]
            whole.update(labels)
            found = f"host programs: {len(labels)}" if labels else ""
        else:
            host_count = 0
            for label, tests in cases.items():
                patterns, matched = patterns_for(name, tests)
                host_count += len(matched)
                chosen = filters.setdefault(label, [])
                chosen += [p for p in patterns if p not in chosen]
            patterns, matched = patterns_for(name, kernel)
            kernel_patterns += [p for p in patterns if p not in kernel_patterns]
            found = (f"kernel tests: {len(matched)} · host cases: {host_count}"
                     if matched or host_count else "")
        if found:
            summary.append(f"'{name}': {found}")
        else:
            unmatched.append(name)

    programs = []
    for label, binary in host:
        if label in whole:
            programs.append((label, binary, []))
        elif filters.get(label):
            programs.append((label, binary, ["--gtest_filter=" + ":".join(filters[label])]))

    groups = ktest_lines(kernel_patterns, line_limit or line_capacity())
    expected = sum(1 for group in groups for test in kernel
                   if any(glob(pattern, test) for pattern in group))
    every = kernel + [test for tests in cases.values() for test in tests]
    return Selection(programs, ["ktest sel=" + ":".join(group) for group in groups], expected,
                     summary, unmatched, {test.split(".")[0] for test in every})


def kernel_tests(symbols: str) -> list[str]:
    """The tests linked into a kernel, from `llvm-nm -S -C` of its ELF."""
    records = RECORD.findall(symbols)
    one = next((int(size, 16) for size, _, _, kind in records if kind == "record"), None)
    if records and one is None:
        raise RuntimeError("no single test record to take a record's size from")
    names = []
    for size, suite, case, kind in records:
        name = f"{suite}.{case}"
        names += ([name] if kind == "record"
                  else [f"{name}/{i}" for i in range(int(size, 16) // one)])
    return names


def gtest_cases(listing: str) -> list[str]:
    """The cases `--gtest_list_tests` printed, the disabled ones left out."""
    names, suite = [], None
    for line in listing.splitlines():
        if line.startswith("  ") and suite:
            case = line.split("#")[0].strip()
            if not (case.startswith("DISABLED_") or "DISABLED_" in suite):
                names.append(suite + case)
        else:
            heading = LISTED_SUITE.fullmatch(line)
            suite = heading[1] if heading else None
    return names


def output_of(command: list[str], cwd: Path) -> str:
    try:
        done = subprocess.run(command, cwd=cwd, capture_output=True, text=True,
                              errors="replace", timeout=120)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise RuntimeError(f"cannot run {command[0]}: {error}") from error
    if done.returncode != 0:
        raise RuntimeError(f"{' '.join(command)}: exit {done.returncode}: {done.stderr[-500:]}")
    return done.stdout


def image_tests(root: Path, out: Path) -> list[str]:
    """The kernel tests linked into the dbg image built in |out|."""
    nm = sorted(root.glob("prebuilt/clang/*/bin/llvm-nm"))
    if not nm:
        raise RuntimeError("no llvm-nm: expected prebuilt/clang/*/bin/llvm-nm")
    return kernel_tests(output_of([str(nm[-1]), "-S", "-C", str(out / KERNEL_ELF)], root))


def discover(root: Path, out: Path, names: list[str]):
    """The arguments of select() after |names|: asked of the built tree in
    |out|, and only as far as the names need."""
    host = host_tests.find(root, out)
    if all(name.startswith("//") for name in names):
        return host, {}, []
    with_gtest = set(host_tests.gn(root, "refs", str(out),
                                   f"{GTEST}({host_tests.HOST_TOOLCHAIN})",
                                   "--all", "--type=executable"))
    programs = [(label, binary) for label, binary in host if label in with_gtest]

    def listed(program):
        label, binary = program
        return label, gtest_cases(output_of([str(out / binary), "--gtest_list_tests"], out))

    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        cases = dict(pool.map(listed, programs))
    return host, cases, image_tests(root, out)
