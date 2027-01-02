"""The kernel's tests as a part of `./ours test`: "ktest all", typed by the
kernel-shell client (`./ours ktest`) into one more boot of the dbg image, once
the other boots are over and only if that image booted. They do not run beside
them: some tests count what other CPUs do in a window of time, and another
machine on the host moves that.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import os
import re
import subprocess
import time
from pathlib import Path

from ours import command
from ours.common import jobs
from ours.emu import instances as emu_instances
from ours.test import hint
from ours.test import selection as named_tests
from ours.test.console import line_capacity
from ours.test.serial_log import KTEST_SUMMARY


def test_output(serial: str, name: str, limit: int = 12) -> list[str]:
    """What test |name| logged at info level between its RUN and its FAILED
    line, apart from ktest's own lines: the numbers a failed check measured."""
    lines: list[str] = []
    running = False
    for line in serial.splitlines():
        if f"ktest: RUN {name}" in line:
            running = True
        elif f"ktest: FAILED {name} " in line:
            break
        elif running and " info] " in line and "ktest: " not in line:
            lines.append(line)
    return lines[:limit]


def run_kernel_tests(root: Path, out: Path, logdir: Path, timeout: float,
                     skip: list[str], commands: list[str] | None = None,
                     expected: int | None = None, suites: list[str] | None = None,
                     label: str = "") -> bool:
    """"ktest all" in a dbg boot of its own, judged by `./ours ktest`.
    Its serial log is kept beside the boot logs as ktest.log. When |suites| is
    given, only those suites/patterns run (less |skip|); otherwise every test
    but |skip| runs. |commands| are typed in place of "ktest all", and between
    them must run |expected| tests."""
    if suites is not None:
        try:
            commands, expected = named_tests.only_suites(
                suites, skip, named_tests.image_tests(root, out), line_capacity())
        except RuntimeError as error:
            print(f"{'ktest':<10} FAIL  {error}")
            return False
        if not commands:
            print(f"{'ktest':<10} FAIL  no kernel test matches {', '.join(suites)}")
            return False
    elif skip:
        try:
            commands, expected = named_tests.all_but(
                skip, named_tests.image_tests(root, out), line_capacity())
        except RuntimeError as error:
            print(f"{'ktest':<10} FAIL  {error}")
            return False
    started = time.monotonic()
    # Waited for here, where the line saying so is seen: `./ours ktest`'s
    # output is captured whole.
    slots = emu_instances.acquire()
    with jobs.stage("ktest") as stage:
        done = subprocess.run(
            [*command("test", "ktest", root=root), "--out", str(out),
             "--boot-timeout", str(timeout), "--command-timeout", str(4 * timeout),
             *(commands or ["ktest all"])],
            cwd=root, env=emu_instances.child_env(os.environ, slots),
            pass_fds=[slot.fileno() for slot in slots],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        for slot in slots:
            slot.close()
        ok = stage.ok = report(root, out, logdir / "ktest.log", done, expected, label, skip,
                               time.monotonic() - started, stage)
    return ok


def report(root: Path, out: Path, log_path: Path, done: subprocess.CompletedProcess,
           expected: int | None, label: str, skip: list[str], elapsed: float,
           stage: jobs.Stage) -> bool:
    """Judges |done|, the `./ours ktest` that ran, by its serial log, which it
    keeps as |log_path|, and prints the verdict."""

    serial = ""
    logs = re.findall(r"^log: (.+)$", done.stdout, re.M)
    if logs and Path(logs[-1]).is_file():
        serial = Path(logs[-1]).read_text(errors="replace")
        log_path.write_text(serial)
    else:
        log_path.write_text(done.stdout)

    summaries = KTEST_SUMMARY.findall(serial)
    counts, ran = "no summary", 0
    if summaries:
        ran, passed, failed, skipped = (sum(map(int, column)) for column in zip(*summaries))
        counts = f"{passed} passed, {failed} failed, {skipped} skipped"
        stage.passed, stage.failed = passed, failed
    ok = done.returncode == 0 and bool(summaries)
    if ok and expected is not None and ran != expected:
        ok = False
        counts += f" · the image's symbols name {expected} such tests, ktest ran {ran}"
    scope_note = f" · {label}" if label else ""
    left_out = f" · {len(skip)} left out: {', '.join(skip)}" if skip else ""
    print(f"{'ktest':<10} {'PASS' if ok else 'FAIL'}  {counts}{scope_note}{left_out} · {elapsed:.1f}s · log {log_path}")
    if not ok:
        failed = [line for line in serial.splitlines() if "ktest: FAIL " in line]
        verdict = [line for line in done.stdout.splitlines() if line.startswith(("ktest ", "boot:"))]
        for line in failed[:10] + verdict[-3:]:
            print(f"    {line[:200]}")
        # The failing checks say what was expected; the test's own lines say
        # what it measured, and a CI run keeps no other copy of them in its log.
        for name in dict.fromkeys(re.findall(r"ktest: FAILED (\S+)", serial)):
            for line in test_output(serial, name):
                print(f"    {name}: {line[:200]}")
        for line in hint.kernel_tests(root, out, serial):
            print(f"    look: {line}")
    return ok
