"""`./ours test`: build the ours kernel, run its host tests, boot both dev
images under QEMU, judge each, and run the kernel's tests.

    ./ours test
    ./ours test --out out/mine
    ./ours test --only dbg --no-build

The host tests (test/host.py) run after the build and before the boots, under
the same build slot (common/host_gate.py), and one failing fails the check like
a failing boot. What a boot is judged by is in test/boot.py, and how the
kernel's tests are run in test/kernel.py.

--profile picks a profile of build/profiles.json: the machine, the build and
what is run (test/profiles.py). Its machine wins over environment variables
such as SMP=1, which otherwise pass straight through to `./ours qemu`, and a
flag wins over both.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import argparse
import os
import subprocess
import time
from pathlib import Path
from typing import Callable

from ours import ROOT
from ours.common import host_gate
from ours.emu import instances as emu_instances, qemu as qemu_boot
from ours.emu.logdir import log_directory
from ours.test import ledger, profiles, selection as named_tests
from ours.test.boot import Boot
from ours.test.host import HostTests
from ours.test.kernel import run_kernel_tests
from ours.test.serial_log import IMAGES

LTO_WARNING = "ignoring -lto_library"  # host linker noise, harmless

DEFAULT_OUT = "out/bringup.x86"

# The flags that shape the booted machine: what a profile may say of it, and
# the disk, which only a flag attaches.
MACHINE_FLAGS = (*profiles.MACHINE, "disk")


def repo_root() -> Path:
    return ROOT


def builds_numa(root: Path, out: Path) -> bool:
    """Whether the kernel built in |out| knows of memory nodes."""
    done = subprocess.run([str(root / "prebuilt/gn/gn"), "args", str(out), "--list=mm_numa",
                           "--short"], cwd=root, capture_output=True, text=True)
    return done.stdout.strip() == "mm_numa = true"


def build(root: Path, out: Path, product: str, gn_args: tuple[str, ...] = (),
          targets: tuple[str, ...] = ()) -> bool:
    """Builds |targets| of |out|, all of it with none, configuring it first
    with |gn_args| as profiles.configure does."""
    if not profiles.configure(root, out, product, gn_args):
        return False

    start = time.monotonic()
    with host_gate.ninja(root / "prebuilt/ninja/ninja", out, *targets) as command:
        ninja = subprocess.run(command, cwd=root, capture_output=True, text=True)
    elapsed = time.monotonic() - start
    if ninja.returncode != 0:
        lines = [l for l in (ninja.stdout + ninja.stderr).splitlines() if LTO_WARNING not in l]
        print("\n".join(lines[-40:]))
        print(f"build      FAILED ({out}, {elapsed:.1f}s)")
        return False
    print(f"build      ok ({out}, {elapsed:.1f}s)")
    return True


def repeated(times: int, run: Callable[[], bool]) -> int:
    """|run| up to |times| times, stopping at the first that fails, so that the
    logs left are that run's."""
    for index in range(1, times + 1):
        if times > 1:
            print(f"{'run':<10} {index}/{times}", flush=True)
        if not run():
            if times > 1:
                print(f"{'repeat':<10} FAIL  run {index} of {times} failed; its logs are kept")
            return 1
    if times > 1:
        print(f"{'repeat':<10} PASS  {times} of {times} runs passed")
    return 0


def prepare(root: Path, out: Path, args: argparse.Namespace) -> bool:
    """The build, unless --no-build, and that it is one the machine can use."""
    if not args.no_build and not build(root, out, args.product, gn_args=args.gn_args,
                                       targets=args.targets):
        return False
    if args.numa and not builds_numa(root, out):
        print(f"{'numa':<10} FAIL  {out} is built with mm_numa off, so its kernel would not see "
              "the nodes; run without --no-build")
        return False
    return True


def run_named(root: Path, out: Path, args: argparse.Namespace) -> int:
    """Builds, then runs only the tests |args.names| mean. No image is booted
    for its own sake: QEMU starts only if a name means a kernel test."""
    with host_gate.build():
        if not prepare(root, out, args):
            return 1
        try:
            chosen = named_tests.select(args.names,
                                        *named_tests.discover(root, out, args.names))
        except RuntimeError as error:
            print(f"{'select':<10} FAIL  {error}")
            return 1
    # A misspelt name runs nothing, so that it cannot pass beside others.
    if chosen.unmatched:
        for name in chosen.unmatched:
            print(f"{'select':<10} FAIL  no test matches '{name}'{chosen.hint(name)}")
        return 1
    for line in chosen.summary:
        print(f"{'select':<10} {line}")
    logdir = log_directory("ours-verify", out)
    logdir.mkdir(parents=True, exist_ok=True)

    def once() -> bool:
        ok = True
        if chosen.programs:
            with host_gate.build():
                tests = HostTests(root, out, logdir, chosen.programs)
                tests.start()
                tests.finish()
            ok = tests.report()
        if chosen.commands:
            ok = run_kernel_tests(root, out, logdir, args.timeout, [], commands=chosen.commands,
                                  expected=chosen.expected) and ok
        return ok

    return repeated(args.repeat, once)


def run_check(root: Path, out: Path, args: argparse.Namespace) -> int:
    """The whole check: the host tests, both images, the kernel's tests."""
    # The build slot covers the build and the host tests, both of them work
    # for every core. The boots come after and take QEMU slots, so this script
    # never holds one kind while it waits for the other.
    with host_gate.build():
        if not prepare(root, out, args):
            return 1
    logdir = log_directory("ours-verify", out)
    logdir.mkdir(parents=True, exist_ok=True)

    def once() -> bool:
        profile = args.chosen
        boots = [Boot(tag, root, out, logdir, args.timeout)
                 for tag in IMAGES if tag in profile.boots and args.only in (None, tag)]
        for b in boots:
            if not b.image.is_file():
                print(f"{b.tag:<10} FAIL  missing image {b.image}")
                return False

        tests = None
        if "host" in profile.run and not (args.no_tests or args.no_host_tests):
            with host_gate.build():
                tests = HostTests(root, out, logdir)
                tests.start()
                tests.finish()

        # Both at once: two boots that each held one slot and waited for the
        # other would wait for ever.
        for b, slot in zip(boots, emu_instances.acquire(len(boots)) if boots else []):
            b.slots = [slot]
        for b in boots:
            b.start()
        pending = list(boots)
        while pending:
            pending = [b for b in pending if not b.poll()]
            time.sleep(0.2)
        for b in boots:
            b.finish()

        passed = {b.tag: b.report() for b in boots}
        results = list(passed.values())
        if tests is not None:
            results.append(tests.report())
        if "dbg" in passed and "ktest" in profile.run and not args.no_tests:
            if not passed["dbg"]:
                print(f"{'ktest':<10} SKIP  the dbg image did not boot")
            else:
                results.append(run_kernel_tests(root, out, logdir, args.timeout, args.ktest_skip))
        if boots:
            print(f"logs       {logdir}/{{{','.join(b.tag for b in boots)}}}.log")
        return all(results)

    return repeated(args.repeat, once)


def with_numa_counts(argv: list[str]) -> list[str]:
    """|argv| with a bare --numa given its 1. argparse would otherwise take the
    test name after it for the node count."""
    return ["--numa=1" if word == "--numa" and not "".join(argv[i + 1:i + 2]).isdigit() else word
            for i, word in enumerate(argv)]


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--out", default=DEFAULT_OUT, help=f"GN build directory (default: {DEFAULT_OUT})")
    parser.add_argument("--product", default="bringup.x86", help="product.arch for `./ours configure` if --out is unconfigured")
    parser.add_argument("--no-build", action="store_true", help="boot what is already built")
    parser.add_argument("--only", choices=sorted(IMAGES), help="boot one image instead of both")
    parser.add_argument("--timeout", type=float, default=60, help="seconds per boot (default: 60)")
    parser.add_argument("--no-tests", action="store_true", help="skip the host tests and the kernel tests")
    parser.add_argument("--no-host-tests", action="store_true",
                        help="skip only the host tests, for a caller that runs them itself")
    parser.add_argument("--ktest-skip", action="append", default=[], metavar="Suite.Name",
                        help="leave this kernel test out of the ktest run; repeat for several")
    parser.add_argument("--profile", default="default", metavar="NAME",
                        help="the machine, the build and what is run, from build/profiles.json")
    parser.add_argument("--repeat", type=int, default=1, metavar="N",
                        help="run the tests up to N times, stopping at the first that fails")
    machine = parser.add_argument_group("the booted machine (each sets the variable of "
                                        "`./ours qemu` of the same name)")
    machine.add_argument("--smp", type=int, metavar="CPUS")
    machine.add_argument("--mem", type=int, metavar="MB")
    machine.add_argument("--numa", type=int, nargs="?", const=1, metavar="NODES",
                         help="memory nodes; alone, the designed four-node machine. Builds with "
                              "mm_numa, in a directory of its own")
    machine.add_argument("--memless", type=int, metavar="NODES", help="nodes without memory; needs --numa 2+")
    machine.add_argument("--slit", action="store_const", const=1, help="give distances; needs --numa 2+")
    machine.add_argument("--disk", metavar="FILE", help="attach a raw file as a virtio-blk disk")
    parser.add_argument("names", nargs="*", metavar="NAME",
                        help="run only these tests: Suite.Case, or a host program's //label; "
                             "`*` may stand in either")
    args = parser.parse_intermixed_args(with_numa_counts(argv))
    if args.names and (args.only or args.no_tests or args.no_host_tests or args.ktest_skip):
        parser.error("test names do not mix with --only, --no-tests, --no-host-tests "
                     "or --ktest-skip")
    if args.repeat < 1:
        parser.error("--repeat takes a number of runs, 1 or more")

    root = repo_root()
    try:
        declared = profiles.load(root)
        args.chosen = profile = declared.get(args.profile)
    except profiles.ProfileError as error:
        parser.error(str(error))
    if profile.sanitizers:
        parser.error(f"profile {profile.name} is built and run by ninja: "
                     f"./ours test --profile {profile.name}")
    if args.only and args.only not in profile.boots:
        parser.error(f"profile {profile.name} does not boot {args.only}")

    machine = dict(profile.machine)
    machine.update((flag, value) for flag in MACHINE_FLAGS
                   if (value := getattr(args, flag)) is not None)
    if (args.memless is not None or args.slit) \
            and int(machine.get("numa") or os.environ.get("NUMA") or 0) < 2:
        parser.error("--memless and --slit shape a generated machine: they need --numa NODES, "
                     "2 or more")
    if args.disk:
        disk = Path(args.disk).resolve()
        if not disk.is_file():
            parser.error(f"--disk: no file {disk}")
        machine["disk"] = str(disk)
    for flag, value in machine.items():
        os.environ[flag.upper()] = str(value)

    # A machine with nodes tests nothing of them on a kernel built without them.
    args.numa = machine.get("numa")
    args.gn_args = profile.gn_args
    if args.numa and profiles.NUMA_ARG not in args.gn_args:
        args.gn_args += (profiles.NUMA_ARG,)
    # A build of its own needs only what is booted, unless host tests run too.
    args.targets = ()
    if args.gn_args and "host" not in profile.run and not args.names:
        name = args.product.split(".")[0]
        args.targets = (f"products/{name}:{name}", qemu_boot.SHIM)

    base = (root / args.out).resolve()
    out = declared.build_dir(base, args.gn_args)
    if out != base:
        print(f"{'profile':<10} building in {os.path.relpath(out, root)}")
    # A pass of the whole check is remembered for `./ours commit`, unless the
    # tree changed under it: other sessions edit while it runs.
    whole = not (args.names or args.only or args.no_tests or args.no_host_tests or args.no_build) \
        and profile.name == "default"
    before = ledger.digest(root) if whole else None
    status = (run_named if args.names else run_check)(root, out, args)
    if status == 0 and before and ledger.digest(root) == before:
        ledger.record(ledger.key(before, root, out, os.environ), args.ktest_skip, root)
    return status
