"""Formats what you changed, with the repository's own tools.

    ./ours check fmt [PATH...]             format changed C/C++ and GN files
    ./ours check fmt cpp|gn PATH...        format one language in place
    ./ours check fmt cpp|gn --check PATH... report only; exit 1 if it would change
    ./ours check fmt cpp|gn --claude-hook  Claude Code PostToolUse payload on stdin

cpp formats only the lines that differ from HEAD, the way `git clang-format`
does it, and a file that is new (not tracked yet) is formatted whole. That is
deliberate: about one C++ file in six in this tree is not clang-format clean,
mostly under system/lib, so formatting a whole existing file would bury a
three-line edit in unrelated churn. Files listed in .clang-format-ignore are
left alone. clang-format comes from the repo's prebuilt LLVM tree, the same one
cpp-write-and-verify names; set CLANG_FORMAT to use another.

gn formats the whole file, since gn cannot format a range, and keeps every list
in its order. `gn format` sorts lists such as sources and deps, and the sorting
is not harmless here: sorting sources changes the order of the object files on
the link line, sorting deps changes the order of the -I directories, and this
tree has headers that shadow each other by include order (a generic arch/
header and the x86 one behind the same prefix). Formatting every GN file that
way changed 153 of the 811 files a build produces, both dev kernel images among
them. So a `# NOSORT` marker, which gn honours, is put above every list
assignment for the duration of the format and taken off again. That what is
left is layout only is checked on every file: the tokens of the result, minus
comments and commas, must equal those of the source, or the file is left
untouched and reported as unsafe. gn comes from prebuilt/gn/gn, so the
canonical form does not depend on which gn is on PATH; set GN to use another.

Neither touches vendored code, submodules, build output or the toolchain. The
Claude Code hooks (.claude/settings.json) run both after every Edit and Write;
a hook never blocks an edit over the formatter's own failure.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import argparse
import fnmatch
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Callable, NamedTuple, Optional

from ours.common import claude_hook as claude_hook_helpers
from ours.common.gitdiff import changed_ranges, diff_section, git_env, has_head, repo_diff


# --- Both languages ----------------------------------------------------------

# Never ours to format: generated, third-party, or another agent's checkout.
SKIP_PREFIXES = ("out/", "prebuilt/", "vendor/", ".legacy/", ".claude/", ".cache/")


class FormatError(Exception):
    """A formatter could not do its job (no tool, or the tool failed): not a verdict on the file."""


def run(args: list[str], cwd: Path, check: bool = True, **kw) -> subprocess.CompletedProcess:
    return subprocess.run(args, cwd=cwd, capture_output=True, text=True, check=check, env=git_env(), **kw)


def repo_top(path: Path) -> Optional[Path]:
    try:
        out = run(["git", "rev-parse", "--show-toplevel"], cwd=path.parent).stdout.strip()
    except (subprocess.CalledProcessError, OSError):
        return None
    return Path(out).resolve() if out else None


def submodule_paths(top: Path) -> list[str]:
    gm = top / ".gitmodules"
    if not gm.is_file():
        return []
    out = run(["git", "config", "--file", ".gitmodules", "--get-regexp", r"^submodule\..*\.path$"], cwd=top, check=False).stdout
    return [line.split(None, 1)[1].strip().rstrip("/") + "/" for line in out.splitlines() if " " in line]


def common_skip_reason(top: Path, rel: str) -> Optional[str]:
    """Why a file is not ours to format, whatever kind of file it is."""
    if rel.startswith(SKIP_PREFIXES):
        return "generated or third-party"
    if any(rel.startswith(p) for p in submodule_paths(top)):
        return "inside a submodule"
    return None


# --- C and C++ ---------------------------------------------------------------

CPP_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inc"}


def find_clang_format(root: Path) -> str:
    override = os.environ.get("CLANG_FORMAT")
    if override:
        return override
    # Prefer the LLVM that also ships clang-tidy: it is the one the build compiles
    # with, and cpp-write-and-verify pairs the two.
    candidates = sorted(root.glob("prebuilt/clang/*/bin/clang-format"),
                        key=lambda p: ((p.parent / "clang-tidy").exists(), p.parts[-3]), reverse=True)
    for c in candidates:
        if os.access(c, os.X_OK):
            return str(c)
    found = shutil.which("clang-format")
    if found:
        return found
    raise FormatError("no clang-format: expected prebuilt/clang/*/bin/clang-format (or set CLANG_FORMAT)")


def ignored_by_file(top: Path, rel: str) -> bool:
    ignore = top / ".clang-format-ignore"
    if not ignore.is_file():
        return False
    for line in ignore.read_text(encoding="utf-8").splitlines():
        pattern = line.strip()
        if pattern and not pattern.startswith("#") and (rel == pattern or fnmatch.fnmatch(rel, pattern)):
            return True
    return False


def cpp_skip_reason(top: Path, rel: str) -> Optional[str]:
    if Path(rel).suffix not in CPP_SUFFIXES:
        return "not C/C++"
    common = common_skip_reason(top, rel)
    if common:
        return common
    if ignored_by_file(top, rel):
        return "listed in .clang-format-ignore"
    return None


def lines_to_format(top: Path, rel: str, diff_cache: Optional[dict] = None) -> Optional[list[tuple[int, int]]]:
    """Ranges to format, [] for nothing to do, None to format the whole file. `diff_cache`
    lets a caller checking many files pay for the repository diff once."""
    tracked = run(["git", "ls-files", "--error-unmatch", "--", rel], cwd=top, check=False).returncode == 0
    if not tracked or not has_head(top):
        return None  # a new file, or a repository with no commits: everything in it is yours
    # Rename detection on, and no pathspec: a `git mv`'d file diffed by its new path alone
    # looks entirely added, and its whole legacy body would be formatted as if it were yours.
    if diff_cache is not None and top in diff_cache:
        diff = diff_cache[top]
    else:
        diff = repo_diff(top)
        if diff_cache is not None:
            diff_cache[top] = diff
    return changed_ranges(diff_section(diff, rel))


def format_cpp(path: Path, check_only: bool = False, clang_format: Optional[str] = None,
                diff_cache: Optional[dict] = None) -> tuple[str, str]:
    """(status, detail): status is 'formatted', 'clean', or 'skipped'."""
    path = path.resolve()
    top = repo_top(path)
    if top is None:
        return "skipped", "not in a git repository"
    try:
        rel = path.relative_to(top).as_posix()
    except ValueError:
        return "skipped", "outside the repository"
    reason = cpp_skip_reason(top, rel)
    if reason:
        return "skipped", reason
    if not path.is_file():
        return "skipped", "no such file"
    ranges = lines_to_format(top, rel, diff_cache)
    if ranges == []:
        return "clean", "no changed lines"

    exe = clang_format or find_clang_format(top)
    args = [exe, "--style=file", "--fallback-style=none"]
    if ranges is not None:
        args += [f"--lines={a}:{b}" for a, b in ranges]
    before = path.read_bytes()
    try:
        result = run(args + [str(path)], cwd=top, check=False)  # to stdout: the file is not touched yet
    except OSError as err:
        raise FormatError(f"cannot run {exe}: {err}")
    if result.returncode != 0:
        raise FormatError(f"clang-format failed on {rel}: {result.stderr.strip()[:300]}")
    after = result.stdout.encode()
    if after == before:
        return "clean", "already formatted"
    if check_only:
        return "formatted", "would change"
    # Write only if the file is still what we formatted: another agent editing the same
    # file in the gap would otherwise lose its change.
    if path.read_bytes() != before:
        return "skipped", "changed while formatting; will be formatted on its next edit"
    path.write_bytes(after)
    return "formatted", "reformatted " + ("the whole file" if ranges is None else "lines " + ", ".join(f"{a}-{b}" for a, b in ranges))


def cpp_hook(stdin_text: str) -> int:
    """PostToolUse: format the file the tool just wrote, and tell the model."""
    path = claude_hook_helpers.edited_path(claude_hook_helpers.read_payload(stdin_text))
    if path is None:
        return 0
    status, detail = format_cpp(path)
    if status != "formatted":
        return 0
    print(claude_hook_helpers.context(
        f"clang-format {detail} in {path.name} (the repo's .clang-format). The file on disk changed, "
        "so Read it again before your next Edit to it."))
    return 0


# --- GN ----------------------------------------------------------------------

GN_SUFFIXES = {".gn", ".gni"}
GN_DOTFILE = ".gn"  # the root dotfile: GN syntax, and it has no suffix as far as pathlib is concerned


def is_gn_file(rel: str) -> bool:
    return Path(rel).suffix in GN_SUFFIXES or Path(rel).name == GN_DOTFILE


def find_gn(root: Path) -> str:
    override = os.environ.get("GN")
    if override:
        return override
    candidate = Path(root).absolute() / "prebuilt/gn/gn"  # absolute: gn runs with the repo as its cwd
    if os.access(candidate, os.X_OK):
        return str(candidate)
    found = shutil.which("gn")
    if found:
        return found
    raise FormatError("no gn: expected prebuilt/gn/gn (or set GN)")


# An assignment whose right-hand side starts a list literal: the statements gn may sort.
ASSIGNMENT = re.compile(r"^(?P<indent>\s*)[A-Za-z_]\w*\s*[+-]?=\s*\[")
NOSORT = "# NOSORT"  # gn honours exactly this comment, immediately above an assignment
# Strings first, so a '#' inside one is not taken for a comment; comments and commas are then dropped.
TOKEN = re.compile(r'"(?:[^"\\\n]|\\.)*"|#[^\n]*|[A-Za-z_]\w*|\d+|[^\s\w"#]')


def tokens(text: str) -> list[str]:
    return [t for t in TOKEN.findall(text) if t != "," and not t.startswith("#")]


def gn_format(exe: str, top: Path, text: str) -> subprocess.CompletedProcess:
    try:
        return run([exe, "format", "--stdin"], cwd=top, check=False, input=text)
    except OSError as err:
        raise FormatError(f"cannot run {exe}: {err}")


def assignment_lines(lines: list[str]) -> list[int]:
    return [i for i, line in enumerate(lines) if ASSIGNMENT.match(line)]


def format_keeping_order(exe: str, top: Path, rel: str, before: str) -> tuple[str, str]:
    """(status, text): the file formatted with its lists left in the order they were written,
    where status is 'ok', 'invalid' (text is gn's error) or 'unsafe' (text says why)."""
    plain = gn_format(exe, Path(top), before)  # the layout gn would give, sorted lists and all
    if plain.returncode != 0:
        # A parse error exits non-zero and is printed on stdout, without a file name because the
        # source came in on stdin ("ERROR at :1:11: ..."): put the name back, as gn itself would.
        message = (plain.stdout or plain.stderr).strip() or "gn could not parse the file"
        return "invalid", message.replace("ERROR at :", f"ERROR at {rel}:", 1)

    # Every list assignment gets a marker, even one the author already marked: two in a row do no
    # harm, and taking one off again below leaves theirs where it was.
    out, k = [], 0
    for line in before.split("\n"):
        m = ASSIGNMENT.match(line)
        if m:
            out.append(f"{m.group('indent')}{NOSORT}")
            k += 1
        out.append(line)
    result = gn_format(exe, Path(top), "\n".join(out))
    if result.returncode != 0:
        return "unsafe", "gn rejected the source once the sort markers were added"

    formatted = []
    for line in result.stdout.split("\n"):
        if ASSIGNMENT.match(line) and formatted and formatted[-1].strip() == NOSORT:
            formatted.pop()  # the marker is ours: take it off again
        formatted.append(line)
    plain_lines = plain.stdout.split("\n")
    plain_at, kept_at = assignment_lines(plain_lines), assignment_lines(formatted)
    if not (k == len(plain_at) == len(kept_at)):
        return "unsafe", f"could not line up its {k} list assignments with gn's output ({len(kept_at)}, {len(plain_at)})"
    # A comment above an assignment makes gn put a blank line before it, so each marker added one
    # that plain gn would not. Give every assignment the blank line, or lack of one, that plain gn
    # gave it; going backwards keeps the indices valid as lines are removed.
    for index in reversed(range(k)):
        at, blank_before = kept_at[index], lambda ls, i: i > 0 and ls[i - 1].strip() == ""  # noqa: E731
        if blank_before(formatted, at) and not blank_before(plain_lines, plain_at[index]):
            del formatted[at - 1]
    after = "\n".join(formatted)
    if tokens(before) != tokens(after):
        return "unsafe", "the result differs from the source by more than layout"
    return "ok", after


def format_gn_file(path: Path, check_only: bool = False, gn: Optional[str] = None) -> tuple[str, str]:
    """(status, detail): status is 'formatted', 'clean', 'invalid', 'unsafe' or 'skipped'."""
    path = path.resolve()
    top = repo_top(path)
    if top is None:
        return "skipped", "not in a git repository"
    try:
        rel = path.relative_to(top).as_posix()
    except ValueError:
        return "skipped", "outside the repository"
    if not is_gn_file(rel):
        return "skipped", "not a GN file"
    reason = common_skip_reason(top, rel)
    if reason:
        return "skipped", reason
    if not path.is_file():
        return "skipped", "no such file"

    exe = gn or find_gn(top)
    before = path.read_bytes()
    status, text = format_keeping_order(exe, top, rel, before.decode("utf-8", errors="replace"))
    if status != "ok":
        return status, text
    after = text.encode()
    if after == before:
        return "clean", "already formatted"
    if check_only:
        return "formatted", "would change"
    if path.read_bytes() != before:  # another agent edited it while we formatted: do not overwrite that
        return "skipped", "changed while formatting; will be formatted on its next edit"
    path.write_bytes(after)
    return "formatted", "reformatted the whole file"


def gn_hook(stdin_text: str) -> int:
    """PostToolUse: format the GN file the tool just wrote, or say why it does not parse."""
    path = claude_hook_helpers.edited_path(claude_hook_helpers.read_payload(stdin_text))
    if path is None:
        return 0
    status, detail = format_gn_file(path)
    if status == "formatted":
        print(claude_hook_helpers.context(
            f"gn format {detail} in {path.name}. The file on disk changed, so Read it again before your next Edit to it."))
    elif status == "invalid":
        print(claude_hook_helpers.block(
            f"{path.name} no longer parses as GN, so the build is broken. Fix this before going on:\n{detail}"))
    elif status == "unsafe":
        print(claude_hook_helpers.context(
            f"gn format was not applied to {path.name}: {detail}. The file is unchanged; keep its layout consistent by hand."))
    return 0


# --- The command -------------------------------------------------------------


class Language(NamedTuple):
    format_file: Callable[..., tuple[str, str]]  # (path, check_only) -> (status, detail)
    hook: Callable[[str], int]
    failing: tuple[str, ...]  # statuses that fail the run even without --check


LANGUAGES = {"cpp": Language(format_cpp, cpp_hook, ()),
             "gn": Language(format_gn_file, gn_hook, ("invalid",))}


def changed_repo_files(top: Path) -> list[str]:
    """Changed and untracked files relative to HEAD in |top|."""
    diff = run(["git", "diff", "-z", "--name-only", "--diff-filter=ACMR", "HEAD"], cwd=top, check=False).stdout
    untracked = run(["git", "ls-files", "-z", "--others", "--exclude-standard"], cwd=top, check=False).stdout
    return sorted({p for p in (diff + untracked).split("\0") if p and (top / p).is_file()})


def format_auto(paths: list[str], check_only: bool) -> int:
    """Format C/C++ and GN files together; with no |paths|, format all changed
    files in the current worktree."""
    top = repo_top(Path.cwd() / ".")
    if not paths:
        if top is None:
            print("fmt: not in a git repository", file=sys.stderr)
            return 2
        paths = [str(top / rel) for rel in changed_repo_files(top)
                 if Path(rel).suffix in CPP_SUFFIXES or is_gn_file(rel)]
        if not paths:
            print("fmt: no changed C/C++ or GN files")
            return 0
    needs_attention = False
    diff_cache: dict = {}
    for p in paths:
        path = Path(p)
        if path.suffix in CPP_SUFFIXES:
            status, detail = format_cpp(path, check_only=check_only, diff_cache=diff_cache)
            failing: tuple[str, ...] = ()
        elif is_gn_file(path.name):
            status, detail = format_gn_file(path, check_only=check_only)
            failing = ("invalid",)
        else:
            status, detail = "skipped", "not C/C++ or GN"
            failing = ()
        print(f"{p}: {status}: {detail}")
        needs_attention |= status in failing or (status == "formatted" and check_only)
    return 1 if needs_attention else 0


def main(argv: list[str]) -> int:
    if not argv or argv[0] not in LANGUAGES:
        parser = argparse.ArgumentParser(prog="ours check fmt", description=__doc__,
                                         formatter_class=argparse.RawDescriptionHelpFormatter)
        parser.add_argument("paths", nargs="*", help="files to format (default: changed C/C++ and GN files)")
        parser.add_argument("--check", action="store_true", help="report what would change, change nothing")
        args = parser.parse_intermixed_args(argv)
        try:
            return format_auto(args.paths, check_only=args.check)
        except FormatError as err:
            print(f"fmt: {err}", file=sys.stderr)
            return 2

    parser = argparse.ArgumentParser(prog=f"ours check fmt {argv[0]}", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("language", choices=sorted(LANGUAGES))
    parser.add_argument("paths", nargs="*")
    parser.add_argument("--check", action="store_true", help="report what would change, change nothing")
    parser.add_argument("--claude-hook", action="store_true", help="read a Claude Code PostToolUse payload on stdin")
    # Intermixed, so that options may come between the language and the paths.
    args = parser.parse_intermixed_args(argv)
    language = LANGUAGES[args.language]
    try:
        if args.claude_hook:
            return language.hook(sys.stdin.read())
        needs_attention = False
        # One diff of the repository serves every C++ file of the run.
        shared = {"diff_cache": {}} if args.language == "cpp" else {}
        for p in args.paths:
            status, detail = language.format_file(Path(p), check_only=args.check, **shared)
            print(f"{p}: {status}: {detail}")
            needs_attention |= status in language.failing or (status == "formatted" and args.check)
        return 1 if needs_attention else 0
    except FormatError as err:
        # Never block an edit over a formatter problem, but never hide it either. A hook
        # exits 1 (shown, not blocking); on the command line 2 tells "could not check"
        # apart from 1, "checked, and it needs attention".
        print(f"format_{args.language}: {err}", file=sys.stderr)
        return 1 if args.claude_hook else 2
