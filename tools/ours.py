#!/usr/bin/env python3
# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
"""One command line to build, test and package ours.

    ./ours build              build the images
    ./ours test               host tests, both boots, kernel tests
    ./ours test 'Steal.*'     only the tests named: Suite.Case, or a host
                              program's //label; `*` may stand in either
    ./ours test --profile numa
                              that profile of build/profiles.json; a set
                              (`verify`, `full`) runs as ninja steps
    ./ours test --list        name the profiles and sets
    ./ours test --repeat 20   up to 20 runs, stopping at the first that fails
    ./ours test --smp 1       the machine: also --mem, --numa, --disk, ...
    ./ours check [--fix]      format, clang-tidy, documents and comments of
                              the files you changed; `--base REV` for commits
    ./ours coverage           what the tests reach
    ./ours package            a Docker image that boots the system

The other commands, listed below, each run one script with the arguments that
follow, from the directory you are in; `--help` after one is the script's own.
It holds no list of targets or tests: GN and the scripts it calls do.

Design: .agents/tasks/ours-cli/DESIGN.md.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Callable

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import host_gate  # noqa: E402
import profiles  # noqa: E402
import qemu_boot  # noqa: E402

SHIM = qemu_boot.SHIM
REQUIRED_TOOLS = (
    "prebuilt/gn/gn",
    "prebuilt/ninja/ninja",
    "prebuilt/clang/llvm-23/bin/clang",
)
DEFAULT_OUT = "out/bringup.x86"
DEFAULT_TAG = "ours:dev"
# The rel image: its serial line is the user shell.
RUNTIME_IMAGE = "kernel.dev.obi"

Runner = Callable[..., int]

# What `./ours test --help` says of the flags boot_check.py takes.
TEST_FLAGS = """\
with a profile that boots or runs plain host tests (not a set), also:
  NAME ...             only these tests: Suite.Case, or a host program's //label
  --repeat N           up to N runs, stopping at the first that fails
  --smp CPUS  --mem MB  --disk FILE
  --numa [NODES]  --memless NODES  --slit
  --only dbg|rel  --no-tests  --no-build  --timeout SECONDS
"""

# Commands that are a script, by the words that name them.
FORWARDS = {
    ("setup", "prebuilt"): "scripts/fetch_prebuilt.py",
    ("setup", "ccache"): "scripts/fetch_ccache.py",
    ("setup", "llvm-coverage"): "scripts/fetch_llvm_coverage.py",
    ("setup", "llvm-runtimes"): "scripts/fetch_llvm_runtimes.py",
    ("setup", "artifacts"): "scripts/activate.py",
    ("setup", "hooks"): "scripts/install_hooks.py",
    ("configure",): "tools/set.py",
    ("ktest",): "scripts/kshell_run.py",
    ("ktest-icount",): "scripts/kshell_run_icount.py",
    ("fuzz",): "scripts/fuzz_host.py",
    ("coverage", "host"): "scripts/cov_host.py",
    ("coverage", "kernel"): "scripts/cov_kernel.py",
    ("run", "vmware"): "scripts/vmware_boot.py",
    ("emu",): "scripts/emu.py",
    ("disk", "gpt"): "scripts/make_gpt_disk.py",
    ("disk", "volume-group"): "scripts/make_vg_disk.py",
    ("perf", "ab"): "scripts/bench_ab.py",
    ("perf", "stats"): "scripts/perf_stats.py",
    ("perf", "flamegraph"): "scripts/flamegraph.py",
    ("perf", "code-size"): "scripts/code_size.py",
    ("perf", "step-count"): "scripts/step_count.py",
    ("check", "docs"): "scripts/lint_docs.py",
    ("check", "comments"): "scripts/verify_production_comments.py",
    ("check", "eyesight"): "scripts/lint_eyesight_comments.py",
    ("check", "external-refs"): "scripts/clean_external_comment_refs.py",
    # After the longer names, which it would otherwise take.
    ("check",): "scripts/check.py",
    ("fmt", "cpp"): "scripts/format_cpp.py",
    ("fmt", "gn"): "scripts/format_gn.py",
    ("ci",): "scripts/ci.py",
    ("docs",): "scripts/gen_api_docs.py",
    ("worktree",): "scripts/new_worktree.py",
}

# Scripts that are no command: libraries, and what a tool other than a person
# starts.
INTERNAL = (
    "scripts/boot_logdir.py",
    "scripts/claude_hook.py",
    "scripts/emu_instances.py",
    "scripts/formatting.py",
    "scripts/gitdiff.py",
    "scripts/host_gate.py",
    "scripts/host_tests.py",
    "scripts/lldb_mcp.py",
    "scripts/lldb_ours.py",
    "scripts/llvm_archive.py",
    "scripts/named_tests.py",
    "scripts/profiles.py",
    "scripts/qemu_boot.py",
    "scripts/qemu_debug.py",
    "scripts/qemu_device.py",
)


def forwarded(argv: list[str]) -> tuple[str, list[str]] | None:
    """The script |argv| names and the arguments left for it."""
    for words, script in FORWARDS.items():
        if tuple(argv[:len(words)]) == words:
            return script, argv[len(words):]
    return None


def group_commands(group: str) -> list[str]:
    return [words[1] for words in FORWARDS if words[0] == group and len(words) == 2]


class Stop(Exception):
    def __init__(self, status: int):
        super().__init__(status)
        self.status = status


class Cli:
    def __init__(self, root: Path, out: Path, run: Runner):
        self.root = root
        self.out = out
        self.runner = run

    def step(self, *command: object, cwd: Path | None = None) -> None:
        arguments = [str(part) for part in command]
        if status := (self.runner(arguments, cwd) if cwd else self.runner(arguments)):
            raise Stop(status)

    def configure(self) -> None:
        if not (self.out / "build.ninja").is_file():
            self.step(sys.executable, self.root / "tools/set.py", "bringup.x86", "--out", self.out)

    def ninja(self, *targets: str) -> None:
        self.configure()
        # `ninja verify` holds the build slot for the whole matrix; its boots
        # inherit that and take QEMU slots of their own.
        with host_gate.ninja(self.root / "prebuilt/ninja/ninja", self.out, *targets) as command:
            self.step(*command)

    def boot_check(self, *extra: str) -> None:
        # It configures and builds what it needs.
        self.step(sys.executable, self.root / ".agents/skills/verify/scripts/boot_check.py",
                  "--out", self.out, *extra)

    def test_profiles(self, names: list[str], extra: list[str]) -> None:
        """Runs each of the profiles and sets |names|, in order. A set and a
        profile of sanitized host tests are ninja steps, which run again only
        what has changed; the rest go to the boot check with |extra|."""
        declared = profiles.load(self.root)
        plan = []  # (ninja targets, or the profile for the boot check)
        for name in names:
            if name in declared.sets:
                targets = [f"build/verify:{name}"]
            else:
                profile = declared.get(name)
                targets = [f"build/verify:host_tests_{run.removeprefix('host-')}"
                           for run in profile.sanitizers]
            if targets and extra:
                print(f"ours: {name} is run by ninja, which takes no {' '.join(extra)}",
                      file=sys.stderr)
                raise Stop(2)
            plan.append((targets, name))
        for targets, name in plan:
            if targets:
                self.ninja(*targets)
            else:
                self.boot_check("--profile", name, *extra)

    def package(self, tag: str, context_only: bool) -> None:
        self.ninja()
        context = self.out / "docker-runtime"
        grub = self.root / "prebuilt/grub"
        env = dict(os.environ,
                   DYLD_FALLBACK_LIBRARY_PATH=f"{self.root}/prebuilt/qemu/lib:{grub}/lib",
                   PATH=f"{grub}/bin:{os.environ.get('PATH', '')}")
        # build_esp() empties its directory first, so the disk is made in a
        # directory of its own inside the context.
        disk = qemu_boot.build_esp(context / "work", self.out / SHIM, self.out / RUNTIME_IMAGE, env)
        shutil.copy2(disk, context / "esp.img")
        shutil.rmtree(context / "work")
        firmware = self.root / "prebuilt/qemu/share/qemu"
        shutil.copy2(firmware / "edk2-x86_64-code.fd", context / "code.fd")
        shutil.copy2(firmware / "edk2-i386-vars.fd", context / "vars.fd")
        if context_only:
            print(f"context    {context}")
            return
        self.step("docker", "build", "-t", tag, "-f", self.root / "docker/runtime.dockerfile", context)
        print(f"run it with: docker run -it --rm {tag}")


def replace_process(command: list) -> int:
    """Becomes |command|, so that its signals and exit status are its own."""
    sys.stdout.flush()
    os.execv(command[0], command)


def run_command(root: Path) -> Runner:
    def run(command: list, cwd: Path | None = None) -> int:
        print("+", " ".join(command), flush=True)
        try:
            return subprocess.call(command, cwd=cwd or root)
        except FileNotFoundError:
            print(f"ours: not found: {command[0]}", file=sys.stderr)
            return 127
    return run


def parse(argv: list[str]) -> argparse.Namespace:
    listing = "\n".join(f"  {' '.join(words):<22} {script}" for words, script in FORWARDS.items())
    parser = argparse.ArgumentParser(prog="ours", description=__doc__,
                                     epilog=f"commands that run one script:\n{listing}",
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--out", default=DEFAULT_OUT, help=f"build directory (default: {DEFAULT_OUT})")
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("build", parents=[common], help="build the images")
    test = commands.add_parser("test", parents=[common], help="run the tests",
                               epilog=TEST_FLAGS, formatter_class=argparse.RawDescriptionHelpFormatter)
    test.add_argument("--profile", action="append", default=[], metavar="NAME",
                      help="a profile or set of build/profiles.json; several with commas")
    test.add_argument("--list", action="store_true", help="name the profiles and sets")
    commands.add_parser("coverage", parents=[common], help="report test coverage")
    package = commands.add_parser("package", parents=[common], help="make the runtime Docker image")
    package.add_argument("--tag", default=DEFAULT_TAG, help=f"image tag (default: {DEFAULT_TAG})")
    package.add_argument("--context-only", action="store_true",
                         help="prepare the files and do not call Docker")
    args, extra = parser.parse_known_args(argv)
    # Only `test` hands what it does not know on: to boot_check.py.
    if extra and not (args.command == "test" and not args.list):
        parser.error(f"unrecognized arguments: {' '.join(extra)}")
    args.extra = extra
    return args


def list_profiles(root: Path) -> None:
    declared = profiles.load(root)
    for profile in declared.profiles.values():
        print(f"{profile.name:<16} {profile.why}")
    for name, members in declared.sets.items():
        print(f"{name:<16} the set: {', '.join(members)}")


def main(argv: list[str], root: Path = ROOT, run: Runner | None = None) -> int:
    # Before the check for tools: `setup` is how they get there.
    if target := forwarded(argv):
        script, rest = target
        command = [sys.executable, str(root / script), *rest]
        return (run or replace_process)(command)
    if len(argv) == 1 and (commands := group_commands(argv[0])) and argv[0] != "coverage":
        print(f"ours: {argv[0]} needs one of: {', '.join(commands)}", file=sys.stderr)
        return 2
    args = parse(argv)
    if missing := [tool for tool in REQUIRED_TOOLS if not (root / tool).is_file()]:
        print("ours: missing tools:", *missing,
              "fetch them with: ./ours setup prebuilt (python3 scripts/fetch_prebuilt.py)",
              sep="\n  ", file=sys.stderr)
        return 2
    out = Path(args.out) if Path(args.out).is_absolute() else root / args.out
    cli = Cli(root, out, run or run_command(root))
    try:
        if args.command == "build":
            cli.ninja()
        elif args.command == "test" and args.list:
            list_profiles(root)
        elif args.command == "test" and args.profile:
            cli.test_profiles([n for names in args.profile for n in names.split(",")], args.extra)
        elif args.command == "test":
            cli.boot_check(*args.extra)
        elif args.command == "coverage":
            cli.ninja("coverage")
        else:
            cli.package(args.tag, args.context_only)
    except profiles.ProfileError as error:
        print(f"ours: {error}", file=sys.stderr)
        return 2
    except Stop as stop:
        return stop.status
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
