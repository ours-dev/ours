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
    ./ours commit [-m MSG]    check, test what the changes call for, commit
    ./ours check [--fix]      format, clang-tidy, documents and comments of
                              the files you changed; `--base REV` for commits
    ./ours coverage           what the tests reach
    ./ours package            a Docker image that boots the system
    ./ours ticket list        the open problems, and who is on each

The other commands, listed below, each run one script with the arguments that
follow, from the directory you are in; `--help` after one is the script's own.
It holds no list of targets or tests: GN and the scripts it calls do.

Design: .agents/tasks/ours-cli/DESIGN.md.
"""

from __future__ import annotations

import sys
from pathlib import Path

if __name__ == "__main__":
    # Run by ./ours: tools/ is where `ours` is imported from, and this
    # directory, whose test/ and coverage/ would shadow other modules, is not.
    sys.path[0] = str(Path(__file__).resolve().parents[1])

import argparse  # noqa: E402
import importlib  # noqa: E402
import os  # noqa: E402
import shlex  # noqa: E402
import shutil  # noqa: E402
import subprocess  # noqa: E402
from typing import Callable  # noqa: E402

# What a built-in command needs, it imports where it runs: a command that is a
# module's, a git hook's among them, loads that module and nothing else.
from ours import ROOT, command  # noqa: E402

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

# What `./ours test --help` says of the flags test/run.py takes.
TEST_FLAGS = """\
with a profile that boots or runs plain host tests (not a set), also:
  NAME ...             only these tests: Suite.Case, or a host program's //label
  --all                run every kernel test and bypass artifact-hash skips
  --integration        use batch/integration tier (subsystem scopes, both boots, all host)
  --ktest Suite        run only this kernel test suite after boots (repeatable)
  --no-ktest           skip kernel tests after boots
  --host-prefix //dir/ run only host tests under this GN label prefix (repeatable)
  --no-boot            skip QEMU boots and debugger checks (host-only runs)
  --force              bypass artifact-hash skips
  --repeat N           up to N runs, stopping at the first that fails
  --smp CPUS  --mem MB  --disk FILE
  --numa [NODES]  --memless NODES  --slit
  --only dbg|rel  --no-tests  --no-build  --timeout SECONDS
"""

# The commands a module runs, by the words that name them: the module and the
# arguments it gets before the ones that follow the words.
FORWARDS = {
    ("setup", "prebuilt"): ("setup.fetch", ("prebuilt",)),
    ("setup", "ccache"): ("setup.fetch", ("ccache",)),
    ("setup", "llvm-coverage"): ("setup.fetch", ("llvm-coverage",)),
    ("setup", "llvm-runtimes"): ("setup.fetch", ("llvm-runtimes",)),
    ("setup", "artifacts"): ("setup.artifacts", ()),
    ("setup", "hooks"): ("setup.hooks", ()),
    ("configure",): ("build.configure", ()),
    ("debug-menu",): ("build.debug_menu", ()),
    ("ktest",): ("test.kshell", ()),
    ("fuzz",): ("test.fuzz", ()),
    ("coverage", "host"): ("coverage.host", ()),
    ("coverage", "kernel"): ("coverage.kernel", ()),
    ("run", "vmware"): ("emu.vmware", ()),
    ("out",): ("build.outdirs", ()),
    ("emu",): ("emu.manage", ()),
    ("monitor",): ("monitor.run", ()),
    ("qemu",): ("emu.qemu", ()),
    ("debug",): ("emu.debug", ()),
    ("disk", "gpt"): ("emu.disk", ("gpt",)),
    ("disk", "volume-group"): ("emu.disk", ("volume-group",)),
    ("perf", "ab"): ("perf.ab", ()),
    ("perf", "stats"): ("perf.stats", ()),
    ("perf", "flamegraph"): ("perf.flamegraph", ()),
    ("perf", "code-size"): ("perf.code_size", ()),
    ("perf", "step-count"): ("perf.step_count", ()),
    ("check", "agents"): ("check.agents", ()),
    ("check", "docs"): ("check.docs", ()),
    ("check", "comments"): ("check.comments", ("production",)),
    ("check", "eyesight"): ("check.comments", ("eyesight",)),
    ("check", "external-refs"): ("check.comments", ("external-refs",)),
    # After the longer names, which it would otherwise take.
    ("check",): ("check.run", ()),
    ("fmt", "cpp"): ("check.format", ("cpp",)),
    ("fmt", "gn"): ("check.format", ("gn",)),
    ("ci",): ("ci", ()),
    ("commit",): ("commit", ()),
    ("merge-check",): ("merge_check", ()),
    ("docs",): ("check.api_docs", ()),
    ("tasks",): ("tasks", ()),
    ("worktree",): ("setup.worktree", ()),
    ("ticket", "nightly"): ("ticket.nightly", ()),
    ("ticket", "landed"): ("ticket.landed", ()),
    # After the longer names, as `check` is.
    ("ticket",): ("ticket.run", ()),
}
# The module `./ours test` runs.
BUILTIN = ("test.run",)
# Those of FORWARDS that have stages to record (common/jobs.py).
STAGED = ("check.run", "commit")
# The commands parse() declares.
OWN = ("build", "test", "coverage", "package")


def forwarded(argv: list[str]) -> tuple[str, str, list[str]] | None:
    """The command |argv| names: its words, its module and that module's
    arguments."""
    for words, (module, preset) in FORWARDS.items():
        if tuple(argv[:len(words)]) == words:
            return " ".join(words), module, [*preset, *argv[len(words):]]
    return None


def call_module(words: str, module: str, argv: list[str]) -> int:
    """Runs the main() of ours.|module| in this process, so that its signals
    and exit status are this command's."""
    sys.argv = [f"ours {words}", *argv]  # what its usage lines and labels say
    return importlib.import_module(f"ours.{module}").main(argv) or 0


Caller = Callable[[str, str, "list[str]"], int]


def group_commands(group: str) -> list[str]:
    return [words[1] for words in FORWARDS if words[0] == group and len(words) == 2]


def command_names() -> list[tuple[str, ...]]:
    """Every command there is, by its words."""
    return [*((name,) for name in OWN), *FORWARDS]


class Stop(Exception):
    def __init__(self, status: int):
        super().__init__(status)
        self.status = status


class Cli:
    def __init__(self, root: Path, out: Path, run: Runner, call: Caller):
        self.root = root
        self.out = out
        self.runner = run
        self.call = call

    def step(self, *command: object, cwd: Path | None = None) -> None:
        arguments = [str(part) for part in command]
        if status := (self.runner(arguments, cwd) if cwd else self.runner(arguments)):
            raise Stop(status)

    def configure(self) -> None:
        if not (self.out / "build.ninja").is_file():
            self.step(*command("configure", "bringup.x86", "--out", self.out, root=self.root))

    def ninja(self, *targets: str, stage: str = "build", note: str = "") -> None:
        from ours.common import host_gate, jobs

        jobs.plan(stage)
        self.configure()
        # `ninja verify` holds the build slot for the whole matrix; its boots
        # inherit that and take QEMU slots of their own.
        with host_gate.ninja(self.root / "prebuilt/ninja/ninja", self.out, *targets) as command, \
                jobs.stage(stage, note):
            self.step(*command)

    def run_test(self, *extra: str) -> None:
        # It configures and builds what it needs.
        if status := self.call("test", "test.run", ["--out", str(self.out), *extra]):
            raise Stop(status)

    def test_profiles(self, names: list[str], extra: list[str]) -> None:
        """Runs each of the profiles and sets |names|, in order. A set and a
        profile of sanitized host tests are ninja steps, which run again only
        what has changed; the rest go to the boot check with |extra|."""
        from ours.test import profiles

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
                self.ninja(*targets, stage="ninja", note=name)
            else:
                self.run_test("--profile", name, *extra)

    def package(self, tag: str, context_only: bool) -> None:
        from ours.emu import qemu as qemu_boot

        self.ninja()
        context = self.out / "docker-runtime"
        tools = qemu_boot.host_tools(root=self.root)
        # build_esp() empties its directory first, so the disk is made in a
        # directory of its own inside the context.
        disk = qemu_boot.build_esp(context / "work", self.out / qemu_boot.SHIM, self.out / RUNTIME_IMAGE,
                                   tools.environ())
        shutil.copy2(disk, context / "esp.img")
        shutil.rmtree(context / "work")
        shutil.copy2(tools.firmware_code, context / "code.fd")
        shutil.copy2(tools.firmware_vars, context / "vars.fd")
        if context_only:
            print(f"context    {context}")
            return
        self.step("docker", "build", "-t", tag, "-f", self.root / "docker/runtime.dockerfile", context)
        print(f"run it with: docker run -it --rm {tag}")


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
    listing = "\n".join(f"  {' '.join(words):<22} tools/ours/{module.replace('.', '/')}.py"
                        for words, (module, _) in FORWARDS.items())
    parser = argparse.ArgumentParser(prog="ours", description=__doc__,
                                     epilog=f"commands that run one module:\n{listing}",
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
    # Only `test` hands what it does not know on: to test/run.py.
    if extra and not (args.command == "test" and not args.list):
        parser.error(f"unrecognized arguments: {' '.join(extra)}")
    args.extra = extra
    return args


def list_profiles(root: Path) -> None:
    from ours.test import profiles

    declared = profiles.load(root)
    for profile in declared.profiles.values():
        print(f"{profile.name:<16} {profile.why}")
    for name, members in declared.sets.items():
        print(f"{name:<16} the set: {', '.join(members)}")


def main(argv: list[str], root: Path = ROOT, run: Runner | None = None,
         call: Caller = call_module) -> int:
    # Before the check for tools: `setup` is how they get there.
    target = forwarded(argv)
    if target and target[1] not in STAGED:
        return call(*target)
    from ours.common import jobs

    with jobs.command(shlex.join(argv)) as job:
        job.status = call(*target) if target else run_builtin(argv, root, run, call)
    return job.status


def run_builtin(argv: list[str], root: Path, run: Runner | None, call: Caller) -> int:
    if len(argv) == 1 and (commands := group_commands(argv[0])) and argv[0] != "coverage":
        print(f"ours: {argv[0]} needs one of: {', '.join(commands)}", file=sys.stderr)
        return 2
    args = parse(argv)
    if missing := [tool for tool in REQUIRED_TOOLS if not (root / tool).is_file()]:
        print("ours: missing tools:", *missing,
              "fetch them with: ./ours setup prebuilt",
              sep="\n  ", file=sys.stderr)
        return 2
    out = Path(args.out) if Path(args.out).is_absolute() else root / args.out
    cli = Cli(root, out, run or run_command(root), call)
    try:
        if args.command == "build":
            cli.ninja()
        elif args.command == "test" and (args.list or args.profile):
            from ours.test import profiles

            try:
                if args.list:
                    list_profiles(root)
                else:
                    cli.test_profiles([n for names in args.profile for n in names.split(",")], args.extra)
            except profiles.ProfileError as error:
                print(f"ours: {error}", file=sys.stderr)
                return 2
        elif args.command == "test":
            cli.run_test(*args.extra)
        elif args.command == "coverage":
            cli.ninja("coverage")
        else:
            cli.package(args.tag, args.context_only)
    except Stop as stop:
        return stop.status
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
