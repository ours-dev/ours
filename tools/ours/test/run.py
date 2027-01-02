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
from ours.common import host_gate, jobs
from ours.common.gitdiff import git_env
from ours.emu import instances as emu_instances, qemu as qemu_boot
from ours.emu.logdir import log_directory
from ours.test import host as host_tests_mod, ledger, plan, profiles, scopes, selection as named_tests
from ours.test.boot import Boot
from ours.test.debugger import SOURCES as DEBUGGER_SOURCES, run_debugger_check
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


def boot_changed_paths(root: Path) -> list[str]:
    """Uncommitted paths that require boot verification (excluding docs,
    tools-only files, and comment-only C/C++ edits). Empty outside a git repo."""
    try:
        paths = plan.changed_files(root)
    except (subprocess.CalledProcessError, OSError):
        return []
    return plan.boot_paths(root, paths)


def resolve_ktest_plan(root: Path, args: argparse.Namespace) -> scopes.KtestPlan:
    integration = getattr(args, "integration", False)
    if args.all:
        resolved = scopes.KtestPlan("all", (), ("all",))
    elif args.no_ktest:
        resolved = scopes.KtestPlan("none", (), ("--no-ktest",))
    elif args.ktest:
        resolved = scopes.KtestPlan("suites", tuple(dict.fromkeys(args.ktest)), ("--ktest",))
    elif (root / scopes.FILE).is_file():
        declared = scopes.load(root)
        changed = boot_changed_paths(root)
        resolved = (
            scopes.resolve(root, changed, declared, integration=integration)
            if changed else scopes.smoke_plan(declared)
        )
    else:
        resolved = scopes.KtestPlan("all", (), ("all",))

    boots = resolved.boots
    if getattr(args, "no_boot", False):
        boots = ()
    elif args.only:
        boots = (args.only,)

    host_prefixes = resolved.host_prefixes
    if getattr(args, "host_prefix", None):
        host_prefixes = tuple(dict.fromkeys(args.host_prefix))
    elif args.all or integration:
        host_prefixes = None

    if boots != resolved.boots or host_prefixes != resolved.host_prefixes:
        return scopes.KtestPlan(resolved.mode, resolved.suites, resolved.reasons,
                                boots=boots, host_prefixes=host_prefixes)
    return resolved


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
    with host_gate.ninja(root / "prebuilt/ninja/ninja", out, *targets) as command, \
            jobs.stage("build") as stage:
        ninja = subprocess.run(command, cwd=root, capture_output=True, text=True)
        stage.ok = ninja.returncode == 0
    elapsed = time.monotonic() - start
    if ninja.returncode != 0:
        lines = [l for l in (ninja.stdout + ninja.stderr).splitlines() if LTO_WARNING not in l]
        print("\n".join(lines[-40:]))
        print(f"build      FAILED ({out}, {elapsed:.1f}s)")
        return False
    print(f"build      ok ({out}, {elapsed:.1f}s)")
    return True


def stages(profile: profiles.Profile, build: bool = True, only: str | None = None,
           tests: bool = True, host: bool = True, ktest: bool = True,
           boots_override: tuple[str, ...] | None = None) -> list[str]:
    """The stages (common/jobs.py) of a check of |profile| with those flags."""
    if only is not None:
        boots = [tag for tag in IMAGES if tag in profile.boots and tag == only]
    elif boots_override is not None:
        boots = [tag for tag in IMAGES if tag in profile.boots and tag in boots_override]
    else:
        boots = [tag for tag in IMAGES if tag in profile.boots]
    typed = "dbg" in boots and "ktest" in profile.run and tests
    return [name for name, wanted in (
        ("build", build), ("host-tests", "host" in profile.run and tests and host),
        *((f"boot-{tag}", True) for tag in boots),
        ("ktest", typed and ktest), ("debugger", typed)) if wanted]


def host_stage(tests: HostTests) -> None:
    """Runs |tests| as a stage, under the build slot."""
    with host_gate.build(), jobs.stage("host-tests") as stage:
        tests.start()
        tests.finish()
        stage.ok = tests.ok()
        stage.passed, stage.failed = tests.count - len(tests.failures), len(tests.failures)


def repeated(times: int, run: Callable[[], bool], names: list[str]) -> int:
    """|run| up to |times| times, stopping at the first that fails, so that the
    logs left are that run's. |names| are its stages."""
    for index in range(1, times + 1):
        if times > 1:
            jobs.round_of(index, times, *names)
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
    if not args.no_build:
        jobs.plan("build")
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
    names = ["host-tests"] * bool(chosen.programs) + ["ktest"] * bool(chosen.commands)
    jobs.plan(*names)

    def once() -> bool:
        ok = True
        if chosen.programs:
            tests = HostTests(root, out, logdir, chosen.programs)
            host_stage(tests)
            ok = tests.report()
        if chosen.commands:
            ok = run_kernel_tests(root, out, logdir, args.timeout, [], commands=chosen.commands,
                                  expected=chosen.expected) and ok
        return ok

    return repeated(args.repeat, once, names)


def run_check(root: Path, out: Path, args: argparse.Namespace) -> int:
    """The check: host tests, boots, and the selected kernel tests."""
    ktest_plan = getattr(args, "ktest_plan", None) or resolve_ktest_plan(root, args)
    wanted_boots = () if getattr(args, "no_boot", False) else (
        (args.only,) if args.only else ktest_plan.boots
    )
    host_prefixes = ktest_plan.host_prefixes
    run_host = (
        not args.no_tests
        and not args.no_host_tests
        and host_prefixes != ()
    )
    names = stages(args.chosen, build=not args.no_build, only=args.only, tests=not args.no_tests,
                   host=run_host, ktest=ktest_plan.mode != "none",
                   boots_override=wanted_boots)
    jobs.plan(*names)
    # The build slot covers the build and the host tests, both of them work
    # for every core. The boots come after and take QEMU slots, so this script
    # never holds one kind while it waits for the other.
    with host_gate.build():
        if not prepare(root, out, args):
            return 1
    logdir = log_directory("ours-verify", out)
    logdir.mkdir(parents=True, exist_ok=True)
    use_cache = not (getattr(args, "force", False) or getattr(args, "all", False)
                     or args.repeat > 1)
    shim = out / qemu_boot.SHIM

    def once() -> bool:
        profile = args.chosen
        boots = [Boot(tag, root, out, logdir, args.timeout)
                 for tag in IMAGES if tag in profile.boots and tag in wanted_boots]
        for b in boots:
            if not b.image.is_file():
                print(f"{b.tag:<10} FAIL  missing image {b.image}")
                return False

        tests = None
        if "host" in profile.run and run_host:
            if host_prefixes is None:
                tests = HostTests(root, out, logdir)
                host_stage(tests)
            else:
                try:
                    all_host = host_tests_mod.find(root, out)
                except host_tests_mod.HostTestsError as error:
                    print(f"host-tests FAIL  {error}")
                    return False
                matched = scopes.filter_host_tests(all_host, host_prefixes)
                if matched:
                    print(f"host-tests scope {', '.join(host_prefixes)} ({len(matched)} binary(s))")
                    tests = HostTests(root, out, logdir,
                                      [(label, binary, []) for label, binary in matched])
                    host_stage(tests)
                else:
                    print(f"host-tests SKIP  no host tests under {', '.join(host_prefixes)}")
                    jobs.skip("host-tests", "out-of-scope")

        passed: dict[str, bool] = {}
        to_boot: list[tuple[Boot, str | None]] = []
        for b in boots:
            b_key = ledger.artifact_key(f"boot-{b.tag}", [b.image, shim], os.environ)
            if use_cache and ledger.boot_passed(b_key):
                print(f"{b.tag:<10} SKIP  unchanged image already passed")
                jobs.skip(f"boot-{b.tag}", "passed-before")
                passed[b.tag] = True
            else:
                to_boot.append((b, b_key))

        # Both at once: two boots that each held one slot and waited for the
        # other would wait for ever.
        for (b, _), slot in zip(to_boot, emu_instances.acquire(len(to_boot)) if to_boot else []):
            b.slots = [slot]
        booting = {}
        for b, _ in to_boot:
            booting[b.tag] = jobs.begin(f"boot-{b.tag}", profile.name * (profile.name != "default"))
            b.start()
        pending = [b for b, _ in to_boot]
        ended = {}
        while pending:
            for b in [b for b in pending if b.poll()]:
                pending.remove(b)
                ended[b.tag] = time.time()
            time.sleep(0.2)
        for b, _ in to_boot:
            b.finish()

        for b, b_key in to_boot:
            ok = b.report()
            booting[b.tag].end(ok, at=ended[b.tag])
            passed[b.tag] = ok
            if ok:
                ledger.record_boot(b_key, root)

        results = list(passed.values())
        if tests is not None:
            results.append(tests.report())
        if "dbg" in passed and "ktest" in profile.run and not args.no_tests:
            if not passed["dbg"]:
                print(f"{'ktest':<10} SKIP  the dbg image did not boot")
                if ktest_plan.mode != "none":
                    jobs.skip("ktest", "no-dbg-boot")
                jobs.skip("debugger", "no-dbg-boot")
            elif ktest_plan.mode == "none":
                why = ", ".join(ktest_plan.reasons) or "disabled"
                print(f"{'ktest':<10} SKIP  {why} (pass --all for full suite)")
            else:
                k_key = ledger.artifact_key("ktest", [out / named_tests.KERNEL_ELF, shim],
                                            os.environ)
                if ktest_plan.mode == "suites":
                    wanted = list(ktest_plan.suites)
                    missing = ledger.ktest_missing(k_key, wanted) if use_cache else wanted
                    scope_label = f"scope: {', '.join(ktest_plan.reasons)} ({len(missing)} suite(s))"
                    if not missing:
                        print(f"{'ktest':<10} SKIP  {', '.join(ktest_plan.reasons)} already passed "
                              "on this kernel ELF")
                        jobs.skip("ktest", "passed-before")
                    else:
                        ok = run_kernel_tests(root, out, logdir, args.timeout, args.ktest_skip,
                                              suites=missing, label=scope_label)
                        results.append(ok)
                        if ok and not args.ktest_skip:
                            ledger.record_ktest(k_key, missing, root)
                else:
                    ok = run_kernel_tests(root, out, logdir, args.timeout, args.ktest_skip)
                    results.append(ok)
                    if ok and not args.ktest_skip:
                        ledger.record_ktest(k_key, None, root)
        # The debugger's commands read the kernel's own structures. Which
        # kernel tests are run says nothing about them, so their check is
        # remembered on its own: a new kernel or new commands run it again.
        if passed.get("dbg") and "ktest" in profile.run and not args.no_tests:
            d_key = ledger.artifact_key(
                "debugger", [out / named_tests.KERNEL_ELF, shim, *DEBUGGER_SOURCES], os.environ)
            if use_cache and ledger.boot_passed(d_key):
                print(f"{'debugger':<10} SKIP  unchanged kernel and commands already passed")
                jobs.skip("debugger", "passed-before")
            else:
                with jobs.stage("debugger") as stage:
                    ok = stage.ok = run_debugger_check(root, out, logdir, args.timeout)
                results.append(ok)
                if ok:
                    ledger.record_boot(d_key, root)
        if to_boot:
            print(f"logs       {logdir}/{{{','.join(b.tag for b, _ in to_boot)}}}.log")
        return all(results)

    return repeated(args.repeat, once, [name for name in names if name != "build"])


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
    parser.add_argument("--no-boot", action="store_true",
                        help="skip QEMU boots (for pure host-test verification)")
    parser.add_argument("--host-prefix", action="append", default=[], metavar="PREFIX",
                        help="run only host tests whose GN label starts with PREFIX; repeatable")
    parser.add_argument("--integration", action="store_true",
                        help="force batch/integration-level scopes (both boots, subsystem scopes, all host tests)")
    parser.add_argument("--timeout", type=float, default=60, help="seconds per boot (default: 60)")
    parser.add_argument("--no-tests", action="store_true", help="skip the host tests and the kernel tests")
    parser.add_argument("--no-host-tests", action="store_true",
                        help="skip only the host tests, for a caller that runs them itself")
    parser.add_argument("--all", action="store_true",
                        help="run every kernel test and bypass artifact-hash skips")
    parser.add_argument("--no-ktest", action="store_true",
                        help="run host tests and boots, skip the kernel tests")
    parser.add_argument("--ktest", action="append", default=[], metavar="Suite",
                        help="run only this kernel test suite (or pattern) after boots; repeat for several")
    parser.add_argument("--force", action="store_true",
                        help="bypass artifact-hash skips and run boots and ktest fresh")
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
    if args.names and (args.only or args.no_boot or args.no_tests or args.no_host_tests
                       or args.host_prefix or args.integration or args.ktest_skip
                       or args.all or args.no_ktest or args.ktest):
        parser.error("test names do not mix with --only, --no-boot, --no-tests, --no-host-tests, "
                     "--host-prefix, --integration, --all, --no-ktest, --ktest or --ktest-skip")
    if args.no_boot and args.only:
        parser.error("--no-boot does not mix with --only")
    if args.all and (args.no_ktest or args.ktest or args.no_tests):
        parser.error("--all does not mix with --no-ktest, --ktest or --no-tests")
    if args.no_ktest and (args.ktest or args.ktest_skip):
        parser.error("--no-ktest does not mix with --ktest or --ktest-skip")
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
    args.ktest_plan = None if args.names else resolve_ktest_plan(root, args)
    full_boots = args.ktest_plan is not None and all(
        tag in args.ktest_plan.boots for tag in profile.boots
    )
    full_host = args.ktest_plan is not None and args.ktest_plan.host_prefixes is None
    recordable = not (args.names or args.only or args.no_boot or args.no_tests
                      or args.no_host_tests or args.host_prefix or args.no_build
                      or args.ktest_skip) and profile.name == "default" and full_boots and full_host
    before = ledger.digest(root) if recordable else None
    status = (run_named if args.names else run_check)(root, out, args)
    if status == 0 and before and ledger.digest(root) == before:
        ledger.record_plan(ledger.key(before, root, out, os.environ),
                           args.ktest_plan.mode, args.ktest_plan.suites, root)
        try:
            dirty = plan.changed_files(root)
            if not dirty:
                tree_oid = subprocess.run(
                    ["git", "rev-parse", "--verify", "--quiet", "HEAD^{tree}"],
                    cwd=root, capture_output=True, text=True, env=git_env(),
                ).stdout.strip()
                if tree_oid:
                    ledger.record_tree(tree_oid, args.ktest_plan.mode, args.ktest_plan.suites, root)
        except (subprocess.CalledProcessError, OSError):
            pass
    return status
