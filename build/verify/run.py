#!/usr/bin/env python3
"""What the actions of //build/verify run: a set of host tests, a boot of the
images in this build directory, or a boot of images built with other arguments.

A run that passes writes its stamp; one that fails removes it, so ninja runs it
again. What exists to be run is GN's to say (//build/verify/BUILD.gn). All
paths ninja passes are relative to the build directory, the working directory.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import argparse
import concurrent.futures
import dataclasses
import hashlib
import json
import os
import platform
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))

from ours import ROOT, command  # noqa: E402
from ours.common import jobs  # noqa: E402
from ours.setup import llvm_runtimes as runtimes  # noqa: E402
from ours.test import host as host_tests  # noqa: E402
from ours.test import profiles  # noqa: E402

TEST_TIMEOUT = 300
IMAGES = ("kernel.dev.dbg_1.obi", "kernel.dev.obi")
SHIM = "kernel.phys_x86.phys.dbg_0/obj/kernel/arch/x86/phys/bootshim/bootshim"
# What QEMU is given: a boot is stale when any of these changes.
BOOTED = IMAGES + (SHIM,)


def sanitizer_env() -> dict[str, str]:
    detect_leaks = "0" if platform.system() == "Darwin" else "1"
    return {"ASAN_OPTIONS": f"detect_leaks={detect_leaks}:abort_on_error=1:halt_on_error=1",
            "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1",
            "TSAN_OPTIONS": "halt_on_error=1:abort_on_error=1",
            "TYSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1"}


def missing_runtimes(kinds: list[str]) -> list[str]:
    try:
        return runtimes.problems(runtimes.find_compiler(None), runtimes.detect_host(),
                                 kinds=kinds)
    except runtimes.FetchError as error:
        return [str(error)]


def write_depfile(out: Path, stamp: Path, depfile: Path, deps: list[str]) -> None:
    depfile.write_text(f"{os.path.relpath(stamp, out)}: {' '.join(deps)}\n")


def run_tests(out: Path, tests: list[tuple[str, str]], stamp: Path, depfile: Path,
              extra_deps: list[str], env: dict[str, str]) -> bool:
    stamp.unlink(missing_ok=True)
    if not tests:
        print("GN names no host test")
        return False
    write_depfile(out, stamp, depfile, [binary for _, binary in tests] + extra_deps)
    # GN is asked while ninja runs, and answers from the build files as they are
    # then, which may name a test the graph ninja is building does not have.
    if missing := [label for label, binary in tests if not (out / binary).is_file()]:
        print("not built:", *missing, "the build files changed while this run was going on; "
              "run it again", sep="\n  ")
        return False
    environment = {**os.environ, **env}

    def run_one(test: tuple[str, str]) -> str:
        label, binary = test
        try:
            done = subprocess.run([str(out / binary)], cwd=out, env=environment,
                                  capture_output=True, text=True, errors="replace",
                                  timeout=TEST_TIMEOUT)
        except subprocess.TimeoutExpired:
            return f"FAIL {label}: no exit within {TEST_TIMEOUT}s"
        if done.returncode == 0:
            return ""
        last = "\n".join((done.stdout + done.stderr).splitlines()[-30:])
        return f"FAIL {label}: exit {done.returncode}\n{last}"

    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 4) as pool:
        failures = [failure for failure in pool.map(run_one, tests) if failure]
    for failure in failures:
        print(failure)
    print(f"host tests: {len(tests) - len(failures)} passed, {len(failures)} failed")
    if failures:
        return False
    stamp.write_text("passed\n")
    return True


def run_command(command: list[str], stamp: Path, env: dict[str, str], cwd: Path) -> bool:
    """Runs |command| in the environment |env|; it passing writes |stamp|."""
    stamp.unlink(missing_ok=True)
    sys.stdout.flush()
    if subprocess.run(command, cwd=cwd, env=env).returncode != 0:
        return False
    stamp.write_text("passed\n")
    return True


def digest(images: list[Path]) -> str:
    return "".join(f"{hashlib.sha256(image.read_bytes()).hexdigest()} {image.name}\n"
                   for image in images)


def already_passed(record: Path, images: list[Path], definition: str = "") -> bool:
    return record.is_file() and record.read_text() == digest(images) + definition


def record_pass(record: Path, images: list[Path], definition: str = "") -> None:
    record.write_text(digest(images) + definition)


def boot(out: Path, profile: str, stamp: Path) -> bool:
    """Boots the profile's images under |out|. The profile alone says what the
    machine is: what the shell running ninja has set for it is dropped."""
    machine = {name.upper() for name in profiles.MACHINE}
    env = {name: value for name, value in os.environ.items() if name not in machine}
    test = command("test", "--out", out, "--profile", profile, "--all", "--no-build",
                   "--no-host-tests", "--timeout", "90")
    return run_command(test, stamp, env, ROOT)


def nested(out: Path, product: str, name: str) -> bool:
    """Builds the images of the profile |name| in its build directory inside
    `out`, and boots them unless these very images passed it before."""
    declared = profiles.load(ROOT)
    profile = declared.get(name)
    directory = declared.build_dir(out, profile.gn_args)
    if not profiles.configure(ROOT, directory, product, profile.gn_args):
        return False
    # Only what is booted: the rest of //:default is the outer build's to check.
    target = product.split(".")[0]
    ninja = [str(ROOT / "prebuilt/ninja/ninja"), "-C", str(directory), "--quiet",
             f"products/{target}:{target}", SHIM]
    sys.stdout.flush()
    if subprocess.run(ninja, cwd=ROOT).returncode != 0:
        return False
    images = [directory / image for image in BOOTED]
    definition = json.dumps(dataclasses.asdict(profile), sort_keys=True)
    record = directory / f"verify_passed.{name}"
    if already_passed(record, images, definition):
        print("unchanged since it last passed: not booted again")
        return True
    record.unlink(missing_ok=True)
    if not boot(out, name, directory / f"verify_stamp.{name}"):
        return False
    record_pass(record, images, definition)
    return True


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("mode", choices=("host-tests", "boot", "nested"))
    parser.add_argument("--stamp", type=Path)
    parser.add_argument("--depfile", type=Path)
    parser.add_argument("--target", help="the group whose host tests to run")
    parser.add_argument("--toolchain", help="the host toolchain they are built in")
    parser.add_argument("--sanitize", action="append", default=[], metavar="KIND",
                        help="a sanitizer runtime the tests are built with")
    parser.add_argument("--profile", help="the profile to boot (build/profiles.json)")
    parser.add_argument("--product", help="product.arch of a build of its own")
    args = parser.parse_args(argv)
    out = Path.cwd()
    env: dict[str, str] = {}

    if args.mode == "boot":
        write_depfile(out, args.stamp.resolve(), args.depfile, list(BOOTED))
        return 0 if boot(out, args.profile, args.stamp.resolve()) else 1
    if args.mode == "nested":
        return 0 if nested(out, args.product, args.profile) else 1
    if args.sanitize:
        if missing := missing_runtimes(args.sanitize):
            print("missing host sanitizer runtimes:", *missing,
                  "install them with: ./ours setup llvm-runtimes "
                  " ".join(f"--only {kind}" for kind in args.sanitize), sep="\n  ")
            return 1
        env.update(sanitizer_env())
    try:
        tests = host_tests.find(ROOT, out, args.toolchain, args.target)
    except host_tests.HostTestsError as error:
        print(error)
        return 1
    manifest = out / "fuzzers.json"
    corpora = [entry["corpus_dir"] for entry in
               (json.loads(manifest.read_text()) if manifest.is_file() else [])
               if entry.get("corpus_dir")]
    data = [os.path.relpath(path, out) for corpus in corpora
            for path in sorted((ROOT / corpus).rglob("*")) if path.is_file()]
    with jobs.stage("host-tests", "+".join(args.sanitize)) as stage:
        stage.ok = run_tests(out, tests, args.stamp.resolve(), args.depfile, data, env)
    return 0 if stage.ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
