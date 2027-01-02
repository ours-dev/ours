#!/usr/bin/env python3
"""What CI runs, as one script that runs the same way on any checkout.

    ./ours ci check --base REV
    ./ours ci verify [--out DIR] [--timeout SECONDS]
    ./ours ci artifacts [--out DIR] [--dest DIR]
    ./ours ci all --base REV [--out DIR] [--timeout SECONDS] [--dest DIR]
    ./ours ci release [--out DIR] [--timeout SECONDS] [--dest DIR]
    ./ours ci nightly [--timeout SECONDS]

The workflows under .github/workflows only check out, restore caches and call
this, so a red run is reproduced by running the same command locally.

check: the pre-commit checks, over everything since REV instead of over the
index: C/C++ lines clang-format clean (`./ours fmt cpp`), GN files in gn's layout
(`./ours fmt gn`), documents in the layout standard (`./ours check docs`), docs/api
documents what their headers generate (`./ours docs --check`), then the
scripts' own unit tests. "Since REV" is from the merge base of REV and HEAD, so
a branch is judged on its own commits, not on what its base gained since. The
checkers compare against HEAD by themselves; here OURS_DIFF_BASE points them at
that merge base instead (tools/ours/common/gitdiff.py). A REV of all zeros, which GitHub
sends for the first push of a branch, means the line of history the branch
was cut from: of origin/main and every origin/baseline/*, the one whose merge
base with HEAD is fewest commits behind it. Unlike the hook, a
checker that cannot run fails the check: on a CI runner that is a broken
setup, not a missing tool on somebody's laptop.

verify: the verify skill's `./ours test` on --out (default out/ci.<arch>): build
bringup.x86, run the host tests, boot both images. The timeout is three times
the skill's, for a runner slower than a workstation.

artifacts: copies into --dest (default out/ci-artifacts) the images named by
the build's product_info.json, their .debug.json lists and the unstripped ELFs
those name, the boot shim GRUB loads before an image, and the boot and
host-test logs, then writes SHA256SUMS for the files at the top (the images,
their lists and the shim: what a release publishes). What
it copies comes from GN's metadata, so a new image needs no edit here. A file
that is missing, after a failed build, is reported and skipped.

all: check, verify and artifacts, in that order. Every one runs whatever the
ones before it found, so one run shows a format slip and a failing boot
together; the exit status is 1 if any failed.

release: verify and artifacts, for a version tag. There is no check: a tag has
no "before" to diff against, and the commit it names was checked when it was
pushed.

nightly: the boots too heavy for every push, `./ours test --profile` for each
of NIGHTLY, each in out/ci-<profile>.x86 and each run whatever the one before
it found. It leaves out the kernel tests `verify` leaves out.
"""
from __future__ import annotations

from ours import ROOT, command
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Optional


from ours.emu.logdir import log_directory  # noqa: E402
from ours.common.gitdiff import BASE_VARIABLE, git_env  # noqa: E402
from ours.emu.qemu import SHIM  # noqa: E402

# The target architecture, not the machine CI runs on. Each has its own product
# and build directory, so one job per architecture can run beside the others.
DEFAULT_ARCH = "x86"
DEFAULT_DEST = "out/ci-artifacts"
# `./ours test`'s default is 60 s a boot; a CI runner has a third of the cores.
DEFAULT_TIMEOUT = 180
# The kernel tests CI leaves out of `ktest`, and why. This one measures how late
# a timer fires against a fixed bound, which is what tells a one-shot timer from
# a periodic one (a median of about 5 ms, with the 10 ms tick). On a CI runner
# timers are a median of 4 to 8 ms late, against under 1 ms on a developer's
# machine, so no bound tells the two apart, and the test fails there with
# nothing wrong in the kernel. It still runs in every local `./ours test`;
# docs/repairs/261215/ci.md records the gap.
KTEST_SKIPPED = ("Timer.OneShotLatenessIsUnderAFifthOfATick",)
# What the nightly run boots, as (profile of build/profiles.json, its flags).
NIGHTLY = (("high-mem", ("--no-tests",)), ("numa", ()))
# What GitHub sends as the "before" commit of a branch's first push.
NO_COMMIT = "0" * 40
# The lines of history a new branch can have been cut from, as ref prefixes
# for git for-each-ref. A branch off the baseline has to be judged from the
# baseline: it diverged from main long ago, and a diff from main would hold
# thousands of files the branch never touched.
FIRST_PUSH_CANDIDATES = (
    "refs/remotes/origin/main",
    "refs/remotes/origin/develop",
    "refs/remotes/origin/baseline/",
)
# The remote-tracking ref of the branch being pushed, which is HEAD itself and
# so never its base. GitHub names the branch in GITHUB_REF_NAME.
PUSHED_BRANCH = "refs/remotes/origin/{}"

SOURCE_SUFFIXES = (".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inc")
GN_SUFFIXES = (".gn", ".gni")


class CiError(Exception):
    """The run could not be set up: an unknown base, an unreadable build."""


# The checkers that judge the lines of the files they are given: the `./ours`
# command that only reports, and the files it takes. `./ours check`
# (`./ours check`) runs these over your changes.
CHECKS = (("format-cpp", ["check", "fmt", "cpp", "--check"], SOURCE_SUFFIXES),
          ("format-gn", ["check", "fmt", "gn", "--check"], GN_SUFFIXES),
          ("lint-docs", ["check", "docs", "--changed"], (".md",)))


def git(*args: str, cwd: Path = ROOT) -> str:
    result = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True,
                            env=git_env())
    if result.returncode != 0:
        raise CiError(f"git {' '.join(args)}: {result.stderr.strip()}")
    return result.stdout


def first_push_base(cwd: Path = ROOT) -> str:
    """The merge base with whichever candidate line HEAD is fewest commits past."""
    refs = git("for-each-ref", "--format=%(refname)", *FIRST_PUSH_CANDIDATES, cwd=cwd).split()
    pushed = os.environ.get("GITHUB_REF_NAME")
    if pushed:
        refs = [ref for ref in refs if ref != PUSHED_BRANCH.format(pushed)]
    if not refs:
        try:
            return git("rev-parse", "HEAD~1", cwd=cwd).strip()
        except CiError as error:
            raise CiError(f"first push: none of {', '.join(FIRST_PUSH_CANDIDATES)} exists") from error
    nearest = None
    for ref in refs:
        try:
            start = git("merge-base", ref, "HEAD", cwd=cwd).strip()
        except CiError:
            continue  # no history in common
        behind = int(git("rev-list", "--count", f"{start}..HEAD", cwd=cwd))
        if nearest is None or behind < nearest[0]:
            nearest = (behind, start)
    if nearest is None:
        raise CiError(f"first push: HEAD shares no history with {', '.join(refs)}")
    return nearest[1]


def merge_base(base: str, cwd: Path = ROOT) -> str:
    if not base or base == NO_COMMIT:
        return first_push_base(cwd=cwd)
    return git("merge-base", base, "HEAD", cwd=cwd).strip()


def changed_paths(base: str, cwd: Path = ROOT) -> list[str]:
    """Files added, copied, modified or renamed from `base` to HEAD."""
    out = git("diff", "--name-only", "-z", "--diff-filter=ACMR", base, "HEAD", cwd=cwd)
    return sorted(path for path in out.split("\0") if path)


def report(name: str, ok: bool, detail: str = "") -> bool:
    print(f"{name:<14} {'PASS' if ok else 'FAIL'}{'  ' + detail if detail else ''}", flush=True)
    return ok


def run_step(name: str, command: list[str], env: Optional[dict] = None) -> bool:
    print(f"--- {name}: {' '.join(command)}", flush=True)
    result = subprocess.run(command, cwd=ROOT, env=env)
    return report(name, result.returncode == 0,
                  "" if result.returncode == 0 else f"exit {result.returncode}")


def check_skill_links(cwd: Path = ROOT) -> list[str]:
    """Verify every skill under .agents/skills/ has a valid symlink in .claude/skills/."""
    skills_root = cwd / ".agents" / "skills"
    claude_skills = cwd / ".claude" / "skills"
    if not skills_root.is_dir():
        return []
    problems: list[str] = []
    expected: dict[str, Path] = {}
    for skill_md in sorted(skills_root.rglob("SKILL.md")):
        skill_dir = skill_md.parent
        expected[skill_dir.name] = skill_dir.resolve()
    if not claude_skills.is_dir():
        if expected:
            problems.append("missing .claude/skills directory")
        return problems
    for name, target in expected.items():
        link = claude_skills / name
        if not link.exists() and not link.is_symlink():
            problems.append(f"missing symlink: .claude/skills/{name} -> {target.relative_to(cwd.resolve())}")
        elif not (link / "SKILL.md").is_file():
            problems.append(f"broken symlink: .claude/skills/{name}")
        elif link.resolve() != target:
            problems.append(f"mismatched symlink: .claude/skills/{name}")
    for entry in sorted(claude_skills.iterdir()):
        if entry.is_symlink() and not (entry / "SKILL.md").is_file():
            msg = f"broken symlink: .claude/skills/{entry.name}"
            if msg not in problems:
                problems.append(msg)
    return problems


def check(base: str) -> bool:
    try:
        start = merge_base(base)
        paths = changed_paths(start)
    except CiError as error:
        return report("check", False, str(error))
    print(f"--- check: {len(paths)} file(s) changed since {start[:12]}", flush=True)
    env = {**os.environ, BASE_VARIABLE: start}
    python = sys.executable
    results = []
    for name, words, suffixes in CHECKS:
        chosen = [path for path in paths if path.endswith(suffixes)]
        if not chosen:
            results.append(report(name, True, "nothing changed"))
            continue
        results.append(run_step(name, command(*words, *chosen), env))
    # Not one of CHECKS: it finds its own files, because |paths| has no deleted header.
    results.append(run_step("api-docs", command("check", "api", "--check"), env))
    if any(path.endswith(SOURCE_SUFFIXES) for path in paths):
        results.append(run_step("verify-comments", command("check", "comments")))
    else:
        results.append(report("verify-comments", True, "nothing changed"))
    link_problems = check_skill_links()
    for problem in link_problems:
        print(f"skill-links: {problem}", flush=True)
    results.append(report("skill-links", not link_problems,
                          "" if not link_problems else f"{len(link_problems)} issue(s)"))
    results.append(run_step("script-tests", [python, "-m", "unittest", "discover", "-s",
                                             "tools/ours/tests", "-p", "test_*.py"]))
    return all(results)


def runner_test(out: str, timeout: float, *flags: str, arch: str = DEFAULT_ARCH) -> list[str]:
    """`./ours test` as a CI runner runs it: full ktest without KTEST_SKIPPED."""
    extra = () if "--no-tests" in flags else ("--all",)
    skip = [flag for name in KTEST_SKIPPED for flag in ("--ktest-skip", name)]
    return [*command("test"), "--out", out, "--product", f"bringup.{arch}",
            "--timeout", str(timeout), *extra, *skip, *flags]


def verify(out: str, timeout: float, arch: str = DEFAULT_ARCH) -> bool:
    return run_step("verify", runner_test(out, timeout, arch=arch))


def nightly(timeout: float) -> bool:
    # A list, so that every profile runs before any failure is answered.
    return all([run_step(profile, runner_test(f"out/ci-{profile}.x86", timeout,
                                              "--profile", profile, *flags))
                for profile, flags in NIGHTLY])


def copy(source: Path, target: Path, missing: list[str]) -> None:
    if not source.is_file():
        missing.append(str(source))
        return
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, target)


def collect(out: Path, dest: Path) -> list[str]:
    """Fills `dest`; returns what it could not find."""
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True)
    missing: list[str] = []
    info = out / "product_info.json"
    records = json.loads(info.read_text(encoding="utf-8")) if info.is_file() else []
    if not records:
        missing.append(str(info))
    for image in (r for r in records if "obi" in r):
        obi_rel = Path(image["obi"])
        copy(out / obi_rel, dest / obi_rel.name, missing)
        listing = out / image["debug_manifest"]
        copy(listing, dest / listing.name, missing)
        if not listing.is_file():
            continue
        # One record names the image itself ("obi", "image", "label"); every
        # binary record names an unstripped ELF ("debug") that went into it.
        for entry in json.loads(listing.read_text(encoding="utf-8")):
            if "debug" in entry:
                copy(out / entry["debug"], dest / "debug" / entry["debug"], missing)
    # Not an image, but nothing boots without it (`./ours qemu`).
    shim_record = next((r for r in records if "bootshim" in r), None)
    shim_rel = shim_record["bootshim"] if shim_record else SHIM
    copy(out / shim_rel, dest / "bootshim", missing)
    logs = log_directory("ours-verify", out.resolve())
    for log in sorted(logs.glob("*.log")) if logs.is_dir() else []:
        copy(log, dest / "logs" / log.name, missing)
    sums = []
    for path in sorted(p for p in dest.iterdir() if p.is_file()):
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        sums.append(f"{digest}  {path.relative_to(dest).as_posix()}\n")
    (dest / "SHA256SUMS").write_text("".join(sums), encoding="utf-8")
    return missing


def artifacts(out: str, dest: str) -> bool:
    try:
        missing = collect(ROOT / out, ROOT / dest)
    except (OSError, ValueError, KeyError) as error:
        return report("artifacts", False, str(error))
    for path in missing:
        print(f"artifacts: missing {path}", flush=True)
    files = sum(1 for p in (ROOT / dest).rglob("*") if p.is_file())
    return report("artifacts", not missing, f"{files} file(s) in {dest}")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    for name in ("check", "verify", "artifacts", "all", "release", "nightly"):
        command = sub.add_parser(name)
        if name in ("check", "all"):
            command.add_argument("--base", required=True,
                                 help="the revision the push or pull request starts from")
        if name in ("verify", "artifacts", "all", "release"):
            command.add_argument("--arch", default=DEFAULT_ARCH,
                                 help=f"target architecture (default: {DEFAULT_ARCH})")
            command.add_argument("--out", help="build directory (default: out/ci.<arch>)")
        if name in ("verify", "all", "release", "nightly"):
            command.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT,
                                 help=f"seconds per boot (default: {DEFAULT_TIMEOUT})")
        if name in ("artifacts", "all", "release"):
            command.add_argument("--dest", default=DEFAULT_DEST, help=f"where artifacts go (default: {DEFAULT_DEST})")
    args = parser.parse_args(argv)
    if "out" in args and not args.out:
        args.out = f"out/ci.{args.arch}"

    results = []
    if args.command in ("check", "all"):
        results.append(check(args.base))
    if args.command in ("verify", "all", "release"):
        results.append(verify(args.out, args.timeout, args.arch))
    if args.command in ("artifacts", "all", "release"):
        results.append(artifacts(args.out, args.dest))
    if args.command == "nightly":
        results.append(nightly(args.timeout))
    return 0 if all(results) else 1

