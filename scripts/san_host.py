#!/usr/bin/env python3
"""Run host tests under AddressSanitizer and UndefinedBehaviorSanitizer.

    python3 scripts/san_host.py [--out out/san-host] [--filter SUBSTR] [--jobs N]

Works in a dedicated GN build directory configured with the host `asan-ubsan`
variant (`select_variant=[{variant="asan-ubsan" host=true}]`), mirroring
scripts/cov_host.py. Requires the compiler-rt sanitizer runtimes installed by
`python3 scripts/fetch_llvm_runtimes.py --only asan --only ubsan`.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import platform
import re
import subprocess
import sys
import time
from pathlib import Path
from typing import Optional

sys.path.insert(0, str(Path(__file__).resolve().parent))

import fetch_llvm_runtimes as runtimes  # noqa: E402
import host_tests  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent

TEST_TIMEOUT = 300

SELECTOR_VARIANT = re.compile(r'variant\s*=\s*"asan-ubsan"')
SELECTOR_HOST = re.compile(r"host\s*=\s*true")


class SanError(Exception):
    """The sanitizer run could not be set up or completed."""


def check_runtimes() -> None:
    try:
        host = runtimes.detect_host()
        compiler = runtimes.find_compiler(None)
        missing = runtimes.problems(compiler, host, kinds=("asan", "ubsan"))
    except runtimes.FetchError as error:
        raise SanError(str(error)) from error
    if missing:
        detail = "\n  ".join(missing)
        raise SanError(
            f"missing host sanitizer runtimes:\n  {detail}\n"
            f"Install them with: python3 scripts/fetch_llvm_runtimes.py --only asan --only ubsan"
        )


def ensure_configured(root: Path, out: Path) -> None:
    args_gn = out / "args.gn"
    if not (out / "build.ninja").is_file():
        print(f"configure  {out} is not configured; running tools/set.py", flush=True)
        result = subprocess.run(
            [sys.executable, "tools/set.py", "bringup.x86", "--out", str(out), "--args",
             'select_variant=[{variant="asan-ubsan" host=true}]'],
            cwd=root, capture_output=True, text=True)
        if result.returncode != 0:
            raise SanError("configure failed:\n" + (result.stdout + result.stderr)[-2000:])
        return
    text = args_gn.read_text() if args_gn.is_file() else ""
    if not (SELECTOR_VARIANT.search(text) and SELECTOR_HOST.search(text)):
        raise SanError(
            f"{out} is not configured for host sanitizers: its args.gn has no "
            f'select_variant selector {{variant="asan-ubsan" host=true}}. Use another '
            f"--out, or update args.gn.")


def filter_tests(tests: list[tuple[str, str]], pattern: Optional[str]) -> list[tuple[str, str]]:
    if not pattern:
        return tests
    return [(label, output) for label, output in tests if pattern in label]


def build(root: Path, out: Path, outputs: list[str]) -> float:
    start = time.monotonic()
    result = subprocess.run([str(root / "prebuilt/ninja/ninja"), "-C", str(out), *outputs],
                            cwd=root, capture_output=True, text=True)
    if result.returncode != 0:
        lines = [line for line in (result.stdout + result.stderr).splitlines()
                 if "-lto_library" not in line]
        raise SanError("build failed:\n" + "\n".join(lines[-40:]))
    return time.monotonic() - start


def sanitizer_env() -> dict[str, str]:
    detect_leaks = "0" if platform.system() == "Darwin" else "1"
    env = dict(os.environ)
    env.setdefault("ASAN_OPTIONS",
                   f"detect_leaks={detect_leaks}:abort_on_error=1:halt_on_error=1")
    env.setdefault("UBSAN_OPTIONS", "print_stacktrace=1:halt_on_error=1")
    return env


def run_tests(out: Path, tests: list[tuple[str, str]], jobs: int) -> list[tuple[str, str]]:
    env = sanitizer_env()

    def run_one(item: tuple[str, str]) -> Optional[tuple[str, str]]:
        label, output = item
        try:
            result = subprocess.run([str(out / output)], cwd=out, env=env, capture_output=True,
                                    text=True, errors="replace", timeout=TEST_TIMEOUT)
        except subprocess.TimeoutExpired:
            return label, f"no exit within {TEST_TIMEOUT}s"
        except OSError as error:
            return label, f"cannot run: {error}"
        if result.returncode != 0:
            tail = (result.stdout + result.stderr).strip().splitlines()[-5:]
            return label, f"exit {result.returncode}: " + " | ".join(tail)
        return None

    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        results = list(pool.map(run_one, tests))
    return [r for r in results if r is not None]


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", default="out/san-host",
                        help="GN build directory (default: out/san-host)")
    parser.add_argument("--filter", default=None,
                        help="only build and run host tests whose GN label contains SUBSTR")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4,
                        help="parallel test processes (default: CPU count)")
    args = parser.parse_args(argv)

    out = (ROOT / args.out).resolve()
    try:
        check_runtimes()
        ensure_configured(ROOT, out)
        tests = filter_tests(host_tests.find(ROOT, out), args.filter)
        if not tests:
            raise SanError("no matching host tests found")
        elapsed_build = build(ROOT, out, [output for _, output in tests])
        print(f"build      PASS  {len(tests)} target(s) in {elapsed_build:.1f}s", flush=True)
        start = time.monotonic()
        failed = run_tests(out, tests, max(1, args.jobs))
        elapsed_run = time.monotonic() - start
        passed = len(tests) - len(failed)
        status = "PASS" if not failed else "FAIL"
        print(f"san-host   {status}  {passed} passed, {len(failed)} failed · {elapsed_run:.1f}s",
              flush=True)
        for label, detail in failed:
            print(f"  FAIL {label}: {detail}", file=sys.stderr)
        return 0 if not failed else 1
    except (SanError, host_tests.HostTestsError) as error:
        print(f"san_host.py: error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
