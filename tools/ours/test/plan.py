"""What the changes of a checkout need run
(.agents/tasks/tiered-verify/DESIGN.md).

Each changed file needs a boot, the tools' unit tests, both or neither, and a
plan is the union. A path this does not know needs a boot: being wrong that way
costs a minute, the other way a broken commit.
"""
from __future__ import annotations

import re
import subprocess
from pathlib import Path

from ours import ROOT
from ours.common.gitdiff import git_env

BOOT = "boot"    # build, host tests, both images, the kernel's tests
TOOLS = "tools"  # the unit tests of tools/ours
EVERYTHING = frozenset({BOOT, TOOLS})

# An entry ending in "/" is a directory, any other one file.
INERT = ("docs/", ".agents/", ".claude/", ".vscode/", "LICENSE", ".gitignore")
INERT_SUFFIXES = (".md", ".code-workspace")
# Nothing on the way from a source to a boot's verdict goes through these.
TOOLS_ONLY = ("tools/ours/check/", "tools/ours/coverage/", "tools/ours/perf/",
              "tools/ours/setup/", "tools/ours/tests/", "tools/ours/ticket/",
              "tools/ours/ci.py",
              "tools/ours/commit.py", ".github/", ".githooks/", ".mcp.json", ".lldbinit",
              ".clang-format", ".clang-tidy", ".clangd")
# A build or a boot does go through the rest of the tools, so a unit test of
# them is not enough.
HARNESS = ("tools/", "ours", "build/profiles.json", "build/test_scopes.json")

C_FAMILY = (".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inc")
# One token of `clang -dump-raw-tokens`: kind, spelling, line.
TOKEN = re.compile(r"^(\w+) +'(.*?)'[ \t]+(?:\[[^\n\]]*\][ \t]*)*Loc=<[^\n]*:(\d+):\d+>[^\n]*$",
                   re.M | re.S)
BLANK = re.compile(r"(?:\s|\\[ntrfv])*")


def under(path: str, entries: tuple[str, ...]) -> bool:
    return any(path.startswith(entry) if entry.endswith("/") else path == entry
               for entry in entries)


def needs(path: str) -> frozenset[str]:
    if under(path, INERT) or path.endswith(INERT_SUFFIXES):
        return frozenset()
    if under(path, TOOLS_ONLY):
        return frozenset({TOOLS})
    if under(path, HARNESS):
        return EVERYTHING
    return frozenset({BOOT})


def compiler() -> str | None:
    found = sorted(ROOT.glob("prebuilt/clang/*/bin/clang++"))
    return str(found[-1]) if found else None


def signature(text: bytes) -> list[tuple[str, str, bool, bool]] | None:
    """The tokens of a C or C++ file as the compiler lexes them, without
    comments and blanks. Each keeps whether it starts a line and whether it
    touches the one before, which is all that layout can mean. None if the
    lexer's output is not fully understood."""
    done = subprocess.run([compiler(), "-x", "c++", "-std=c++2c", "-fsyntax-only", "-Xclang",
                           "-dump-raw-tokens", "-"], input=text, capture_output=True)
    listing = done.stderr.decode(errors="backslashreplace")
    tokens = TOKEN.findall(listing)
    if done.returncode != 0 or len(tokens) != listing.count("Loc=<"):
        return None
    found, last_line, touching = [], None, False
    for kind, spelling, line in tokens:
        if kind == "comment" or (kind == "unknown" and BLANK.fullmatch(spelling)):
            touching = False
            continue
        found.append((kind, spelling, line != last_line, touching))
        last_line, touching = line, True
    return found


def same_code(old: str | bytes, new: str | bytes) -> bool:
    """Whether two versions of a file differ in comments and layout alone."""
    before, after = (signature(text.encode() if isinstance(text, str) else text)
                     for text in (old, new))
    return before is not None and before == after


def git(root: Path, *arguments: str) -> list[str]:
    done = subprocess.run(["git", *arguments], cwd=root, capture_output=True, text=True,
                          check=True, env=git_env())
    return [entry for entry in done.stdout.split("\0") if entry]


def changed_files(root: Path, base: str = "HEAD") -> list[str]:
    """What differs from HEAD, staged or not, new and deleted files and
    submodules included; with another |base|, what was committed since too."""
    paths = {entry[3:] for entry in git(root, "status", "--porcelain=v1", "-z", "--no-renames",
                                        "--untracked-files=all", "--ignore-submodules=none")}
    if base != "HEAD":
        paths.update(git(root, "diff", "-z", "--name-only", "--no-renames", base, "HEAD"))
    return sorted(paths)


def unchanged_code(root: Path, base: str, path: str) -> bool:
    file = root / path
    if not path.endswith(C_FAMILY) or not file.is_file() or compiler() is None:
        return False
    def blob(revision: str) -> bytes | None:
        shown = subprocess.run(["git", "show", f"{revision}:{path}"], cwd=root,
                               capture_output=True, env=git_env())
        return shown.stdout if shown.returncode == 0 else None

    # The index is what a commit takes, and it can hold code the file no longer
    # does.
    old, now, staged = blob(base), file.read_bytes(), blob("")
    return old is not None and all(same_code(old, text) for text in {now, staged or now})


def boot_paths(root: Path, paths: list[str], base: str = "HEAD") -> list[str]:
    """The subset of |paths| that require boot verification (excluding docs,
    tools-only files, and comment-only C/C++ edits)."""
    return [path for path in paths
            if BOOT in needs(path) and not unchanged_code(root, base, path)]


def make(root: Path, paths: list[str], base: str = "HEAD") -> frozenset[str]:
    needed: set[str] = set()
    for path in paths:
        these = needs(path)
        if BOOT in these - needed and unchanged_code(root, base, path):
            these -= {BOOT}
        needed |= these
    return frozenset(needed)
