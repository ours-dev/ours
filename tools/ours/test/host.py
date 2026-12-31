#!/usr/bin/env python3
"""Which tests run on the build machine: the one rule the scripts that run them share.

The host tests are the executables GN marks testonly, in the host toolchain, that
//:default builds. testonly is GN's own mark for a test, in the sense that only a
testonly target may depend on one; it is not a label that says "test", so
benchmarks carry it too, and //benches is left out, since a benchmark reports
timings and does not pass or fail.

The list is asked of GN each time and kept nowhere, so a test is found as soon as
it is in //:default: the testonly executables of the host toolchain (`gn ls`),
those of them the default build reaches (`gn desc //:default deps --all`), and
the file each one links (`gn outputs`).

Used by the `ours-verify` skill's `./ours test` and by `./ours coverage host`.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import concurrent.futures
import json
import subprocess
import threading
import time
from pathlib import Path


HOST_TOOLCHAIN = "//build/toolchain/ours:host"
# Benchmarks are testonly too, but report timings and do not pass or fail.
NOT_TESTS = ("//benches/",)


class HostTestsError(RuntimeError):
    """GN could not say which the host tests are."""


def live_fuzzer_labels(out: Path) -> set[str]:
    """Labels of fuzz targets built with live libFuzzer (never exit on their own).
    In normal and asan-ubsan builds `live` is false so fuzzers run as smoke tests."""
    manifest = out / "fuzzers.json"
    if not manifest.is_file():
        return set()
    try:
        entries = json.loads(manifest.read_text())
    except (OSError, ValueError):
        return set()
    return {entry["label"] for entry in entries if entry.get("live")}


def gn(root: Path, *args: str) -> list[str]:
    result = subprocess.run([str(root / "prebuilt/gn/gn"), *args], cwd=root,
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise HostTestsError(f"gn {args[0]}: {(result.stdout + result.stderr).strip()[-500:]}")
    return [line.strip() for line in result.stdout.splitlines() if line.strip()]


def find(root: Path, out: Path, toolchain: str = HOST_TOOLCHAIN,
         target: str = "//:default") -> list[tuple[str, str]]:
    """(label, file relative to `out`) of every host test, in label order; empty
    if `target` builds none in `toolchain`. `out` is a GN build directory that
    has been generated."""
    suffix = f"({toolchain})"
    skip_live = live_fuzzer_labels(out)
    tests = {label for label in gn(root, "ls", str(out), "--testonly=true", "--type=executable")
             if label.endswith(suffix)
             and not label.startswith(NOT_TESTS)
             and label not in skip_live}
    built = set(gn(root, "desc", str(out), target, "deps", "--all"))
    labels = sorted(tests & built)
    if not labels:
        return []
    outputs = gn(root, "outputs", str(out), *labels)
    if len(outputs) != len(labels):
        raise HostTestsError(f"gn outputs gave {len(outputs)} files for {len(labels)} tests")
    return list(zip(labels, outputs))

HOST_TEST_JOBS = 4       # beside two QEMUs; all of them take about 10s at this
HOST_TEST_TIMEOUT = 300  # seconds for one test binary


class HostTests:
    """Runs the host tests on a thread of its own, beside the boots.

    The list comes from GN rather than from this file, by the rule in
    find(), so a test is run as soon as it is in //:default.
    Each runs from the build directory, as ninja would run it, and passes
    when it exits 0.
    """

    def __init__(self, root: Path, out: Path, logdir: Path,
                 chosen: list[tuple[str, str, list[str]]] | None = None):
        self.root = root
        self.out = out
        self.chosen = chosen  # (label, file, arguments) in place of every test
        self.log_path = logdir / "host-tests.log"
        self.labels: list[str] = []
        self.problem: str | None = None  # why the tests could not be found or run
        self.failures: list[tuple[str, str, str]] = []  # label, status, output
        self.count = 0
        self.elapsed = 0.0
        self.thread: threading.Thread | None = None

    def find(self) -> list[tuple[str, Path, list[str]]]:
        chosen = self.chosen
        if chosen is None:
            chosen = [(label, binary, []) for label, binary in find(self.root, self.out)]
        return [(label, self.out / binary, arguments) for label, binary, arguments in chosen]

    def run_one(self, test: tuple[str, Path, list[str]]) -> tuple[str, str, str]:
        label, binary, arguments = test
        try:
            result = subprocess.run([str(binary), *arguments], cwd=self.out, capture_output=True,
                                    text=True, errors="replace", timeout=HOST_TEST_TIMEOUT)
        except subprocess.TimeoutExpired:
            return label, f"no exit within {HOST_TEST_TIMEOUT}s", ""
        except OSError as error:
            return label, f"cannot run: {error}", ""
        status = "ok" if result.returncode == 0 else f"exit {result.returncode}"
        return label, status, result.stdout + result.stderr

    def run(self) -> None:
        start = time.monotonic()
        try:
            tests = self.find()
        except RuntimeError as error:
            self.problem = str(error)
            return
        self.count = len(tests)
        with concurrent.futures.ThreadPoolExecutor(HOST_TEST_JOBS) as pool:
            results = list(pool.map(self.run_one, tests))
        self.elapsed = time.monotonic() - start
        self.failures = [r for r in results if r[1] != "ok"]
        with open(self.log_path, "w") as log:
            for label, status, output in results:
                log.write(f"=== {label}: {status}\n{output}\n")

    def start(self) -> None:
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def finish(self) -> None:
        assert self.thread is not None
        self.thread.join()

    def ok(self) -> bool:
        return self.problem is None and self.count > 0 and not self.failures

    def report(self) -> bool:
        if self.problem is not None:
            print(f"{'host-tests':<10} FAIL  {self.problem}")
            return False
        if self.count == 0:
            print(f"{'host-tests':<10} FAIL  GN found no host tests in //:default")
            return False
        passed = self.count - len(self.failures)
        ok = self.ok()
        print(f"{'host-tests':<10} {'PASS' if ok else 'FAIL'}  {passed} passed, "
              f"{len(self.failures)} failed · {self.elapsed:.1f}s · log {self.log_path}")
        for label, status, output in self.failures[:10]:
            print(f"  {label}: {status}")
            for line in output.strip().splitlines()[-8:]:
                print(f"    {line[:200]}")
        return ok
