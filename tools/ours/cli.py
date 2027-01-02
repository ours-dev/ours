#!/usr/bin/env python3
# Copyright 2026 The Ours Authors. All rights reserved.
# Use of this source code is governed by the BSD-style license that can be
# found in the LICENSE file.
"""One command line to build, test, run, and manage ours.

Daily workflow:
  build     Build images (subcommands: config, out, package, ide, cache)
  test      Run scoped tests (subcommands: ktest, fuzz, cov, ci)
  check     Lint, format, tidy and docs (subcommands: fmt, docs, api, comments, agents)
  commit    Verify changes and create a git commit
  merge     Verify branch readiness and gate merges into trunks
  run       Boot, emulate, debug and monitor (subcommands: qemu, start/stop/console/ls/show/add-disk, debug, monitor, vmware, disk)

Workspace & tools:
  wt        Create worktrees with shared build cache and hooks (new, ls, hooks, rm)
  ticket    Manage shared tickets and task docs (list, new, claim, done, sync, tasks, nightly, landed)
  perf      Kernel benchmarks and profiling (ab, stats, flamegraph, size, steps)
  setup     Install toolchains, hooks and global `ours` command (prebuilt, ccache, llvm-*, artifacts, hooks, link)

Run `ours <command> --help` for flags and subcommands, or `ours --help --all`
for the full flat command list.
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
import shlex  # noqa: E402
import shutil  # noqa: E402
import subprocess  # noqa: E402
from typing import Callable  # noqa: E402

from ours import ROOT, command  # noqa: E402

REQUIRED_TOOLS = (
    "prebuilt/gn/gn",
    "prebuilt/ninja/ninja",
    "prebuilt/clang/llvm-23/bin/clang",
)
DEFAULT_OUT = "out/bringup.x86"
DEFAULT_TAG = "ours:dev"
RUNTIME_IMAGE = "kernel.dev.obi"

Runner = Callable[..., int]
Caller = Callable[[str, str, "list[str]"], int]

BUILD_SUBS = """\
subcommands:
  config [PRODUCT.ARCH]   configure a GN build directory with shared ccache
  out [rm ...]            list or prune build directories across worktrees
  package [--tag TAG]     build the runtime Docker image
  ide [--check]           regenerate VS Code debug menu
  cache [--check|--zero]  inspect or manage the shared ccache compiler cache
"""

TEST_FLAGS = """\
subcommands:
  ktest ...               boot dev image and run kshell / ktest commands
  fuzz ...                build and run host libFuzzer targets
  cov [host|kernel]       run coverage build or host/kernel coverage report
  ci ...                  reproduce GitHub CI checks locally

with a profile that boots or runs plain host tests (not a set), also:
  NAME ...                only these tests: Suite.Case, or a host program's //label
  --all                   run every kernel test and bypass artifact-hash skips
  --integration           use batch/integration tier (subsystem scopes, both boots, all host)
  --ktest Suite           run only this kernel test suite after boots (repeatable)
  --no-ktest              skip kernel tests after boots
  --host-prefix //dir/    run only host tests under this GN label prefix (repeatable)
  --no-boot               skip QEMU boots and debugger checks (host-only runs)
  --force                 bypass artifact-hash skips
  --repeat N              up to N runs, stopping at the first that fails
  --smp CPUS  --mem MB  --disk FILE
  --numa [NODES]  --memless NODES  --slit
  --only dbg|rel  --no-tests  --no-build  --timeout SECONDS
"""

GROUP_HELP = {
    "run": """\
usage: ours run [SUBCOMMAND] [args...]

Boot, emulate, debug and monitor ours (bare `ours run` boots QEMU in foreground):
  qemu ...          boot a kernel image in foreground QEMU
  start ...         start a background emulator (`--console`, `--debug`, `--gui`)
  stop [NAME|--all] stop running emulator(s)
  console [NAME]    attach to a running emulator's serial console (Ctrl-] detaches)
  ls                list running and queued emulators across worktrees
  show NAME         show emulator details and QMP socket path
  add-disk ...      hot-plug a block device over QMP
  debug ...         boot under LLDB with kernel helpers loaded
  monitor [NAME]    launch the web kernel monitor and task dashboard
  vmware ...        boot an image under VMware
  disk gpt|vg ...   create raw GPT or volume-group test disk images
""",
    "perf": """\
usage: ours perf <SUBCOMMAND> [args...]

Kernel benchmarks and profiling:
  ab ...            collect paired A/B in-kernel benchmark samples across two trees
  stats ...         compute summary statistics from benchmark samples
  flamegraph ...    record, fold and render kernel flame graphs
  size ...          measure executed code bytes for an operation
  steps ...         count guest instructions between two entries via single-stepping
""",
}

# Longer prefixes come before shorter prefixes so `forwarded()` picks the most
# specific match first.
FORWARDS = {
    # build
    ("build", "config"): ("build.configure", ()),
    ("build", "out"): ("build.outdirs", ()),
    ("build", "ide"): ("build.debug_menu", ()),
    ("build", "cache"): ("build.cache", ()),
    # test
    ("test", "ktest"): ("test.kshell", ()),
    ("test", "fuzz"): ("test.fuzz", ()),
    ("test", "cov", "host"): ("coverage.host", ()),
    ("test", "cov", "kernel"): ("coverage.kernel", ()),
    ("test", "ci"): ("ci", ()),
    # check
    ("check", "fmt"): ("check.format", ()),
    ("check", "docs"): ("check.docs", ()),
    ("check", "api"): ("check.api_docs", ()),
    ("check", "comments"): ("check.comments", ()),
    ("check", "agents"): ("check.agents", ()),
    ("check",): ("check.run", ()),
    # commit & merge
    ("commit",): ("commit", ()),
    ("merge",): ("merge_check", ()),
    # run (emu, qemu, debug, monitor, vmware, disk)
    ("run", "qemu"): ("emu.qemu", ()),
    ("run", "start"): ("emu.manage", ("start",)),
    ("run", "stop"): ("emu.manage", ("stop",)),
    ("run", "console"): ("emu.manage", ("console",)),
    ("run", "ls"): ("emu.manage", ("list",)),
    ("run", "show"): ("emu.manage", ("show",)),
    ("run", "add-disk"): ("emu.manage", ("add-disk",)),
    ("run", "debug"): ("emu.debug", ()),
    ("run", "monitor"): ("monitor.run", ()),
    ("run", "vmware"): ("emu.vmware", ()),
    ("run", "disk"): ("emu.disk", ()),
    ("run",): ("emu.qemu", ()),
    # worktree
    ("wt",): ("setup.worktree", ()),
    # ticket & tasks
    ("ticket", "nightly"): ("ticket.nightly", ()),
    ("ticket", "landed"): ("ticket.landed", ()),
    ("ticket", "sync"): ("ticket.sync", ()),
    ("ticket", "tasks"): ("tasks", ()),
    ("ticket",): ("ticket.run", ()),
    # perf
    ("perf", "ab"): ("perf.ab", ()),
    ("perf", "stats"): ("perf.stats", ()),
    ("perf", "flamegraph"): ("perf.flamegraph", ()),
    ("perf", "size"): ("perf.code_size", ()),
    ("perf", "steps"): ("perf.step_count", ()),
    # setup
    ("setup", "prebuilt"): ("setup.fetch", ("prebuilt",)),
    ("setup", "ccache"): ("setup.fetch", ("ccache",)),
    ("setup", "llvm-coverage"): ("setup.fetch", ("llvm-coverage",)),
    ("setup", "llvm-runtimes"): ("setup.fetch", ("llvm-runtimes",)),
    ("setup", "artifacts"): ("setup.artifacts", ()),
    ("setup", "hooks"): ("setup.hooks", ()),
    ("setup", "link"): ("setup.link", ()),
    ("setup",): ("setup.fetch", ("all",)),
}

BUILTIN = ("test.run",)
STAGED = ("check.run", "commit")
OWN = ("build", "test")
OWN_SUBCOMMANDS = (("build", "package"), ("test", "cov"))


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
    sys.argv = [f"ours {words}", *argv]
    return importlib.import_module(f"ours.{module}").main(argv) or 0


def group_commands(group: str) -> list[str]:
    return [words[1] for words in FORWARDS if words[0] == group and len(words) == 2]


def command_names() -> list[tuple[str, ...]]:
    """Every canonical command there is, by its words."""
    return [*((name,) for name in OWN), *OWN_SUBCOMMANDS, *FORWARDS]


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

    def step(self, *command_args: object, cwd: Path | None = None) -> None:
        arguments = [str(part) for part in command_args]
        if status := (self.runner(arguments, cwd) if cwd else self.runner(arguments)):
            raise Stop(status)

    def configure(self) -> None:
        if not (self.out / "build.ninja").is_file():
            self.step(*command("build", "config", "bringup.x86", "--out", self.out, root=self.root))

    def ninja(self, *targets: str, stage: str = "build", note: str = "") -> None:
        from ours.common import host_gate, jobs

        jobs.plan(stage)
        self.configure()
        with host_gate.ninja(self.root / "prebuilt/ninja/ninja", self.out, *targets) as cmd, \
                jobs.stage(stage, note):
            self.step(*cmd)

    def run_test(self, *extra: str) -> None:
        if status := self.call("test", "test.run", ["--out", str(self.out), *extra]):
            raise Stop(status)

    def test_profiles(self, names: list[str], extra: list[str]) -> None:
        """Runs each of the profiles and sets |names|, in order."""
        from ours.test import profiles

        declared = profiles.load(self.root)
        plan = []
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
    def run(cmd: list, cwd: Path | None = None) -> int:
        print("+", " ".join(cmd), flush=True)
        try:
            return subprocess.call(cmd, cwd=cwd or root)
        except FileNotFoundError:
            print(f"ours: not found: {cmd[0]}", file=sys.stderr)
            return 127
    return run


def print_help(show_all: bool = False) -> None:
    print("usage: ours <command> [args...]\n")
    print(__doc__.strip())
    if show_all:
        print("\nAll commands:")
        for words in sorted(command_names()):
            print(f"  ours {' '.join(words)}")


def parse(argv: list[str]) -> argparse.Namespace:
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--out", default=DEFAULT_OUT, help=f"build directory (default: {DEFAULT_OUT})")

    if argv[:2] == ["build", "package"]:
        pkg = argparse.ArgumentParser(prog="ours build package", parents=[common],
                                      description="Build the runtime Docker image.")
        pkg.add_argument("--tag", default=DEFAULT_TAG, help=f"image tag (default: {DEFAULT_TAG})")
        pkg.add_argument("--context-only", action="store_true",
                         help="prepare the files and do not call Docker")
        args = pkg.parse_args(argv[2:])
        args.command = "build package"
        args.extra = []
        return args

    if argv[:2] == ["test", "cov"]:
        cov = argparse.ArgumentParser(prog="ours test cov", parents=[common],
                                      description="Run coverage build (or `ours test cov host|kernel`).")
        args = cov.parse_args(argv[2:])
        args.command = "test cov"
        args.extra = []
        return args

    parser = argparse.ArgumentParser(prog="ours", description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("build", parents=[common], help="build the images",
                        epilog=BUILD_SUBS, formatter_class=argparse.RawDescriptionHelpFormatter)
    test = commands.add_parser("test", parents=[common], help="run the tests",
                               epilog=TEST_FLAGS, formatter_class=argparse.RawDescriptionHelpFormatter)
    test.add_argument("--profile", action="append", default=[], metavar="NAME",
                      help="a profile or set of build/profiles.json; several with commas")
    test.add_argument("--list", action="store_true", help="name the profiles and sets")
    args, extra = parser.parse_known_args(argv)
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
    if not argv or argv in (["-h"], ["--help"], ["--help", "--all"], ["-h", "--all"]):
        print_help(show_all="--all" in argv)
        return 0 if argv else 2
    if len(argv) == 2 and argv[0] in GROUP_HELP and argv[1] in ("-h", "--help"):
        print(GROUP_HELP[argv[0]].strip())
        return 0

    target = forwarded(argv)
    if target and target[1] not in STAGED:
        return call(*target)
    from ours.common import jobs

    with jobs.command(shlex.join(argv)) as job:
        job.status = call(*target) if target else run_builtin(argv, root, run, call)
    return job.status


def run_builtin(argv: list[str], root: Path, run: Runner | None, call: Caller) -> int:
    if len(argv) == 1 and argv[0] in GROUP_HELP and argv[0] != "run":
        print(GROUP_HELP[argv[0]].strip(), file=sys.stderr)
        return 2
    if argv and not argv[0].startswith("-") and argv[0] not in OWN:
        top = sorted({words[0] for words in command_names()})
        print(f"ours: unknown command {argv[0]!r} (choose from: {', '.join(top)}; try `ours --help`)",
              file=sys.stderr)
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
        elif args.command == "build package":
            cli.package(args.tag, args.context_only)
        elif args.command == "test cov":
            cli.ninja("coverage")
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
    except Stop as stop:
        return stop.status
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
