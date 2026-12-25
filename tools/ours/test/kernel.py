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
from ours.emu import instances as emu_instances
from ours.test import hint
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


def ktest_command(skip: list[str]) -> str:
    """"ktest all", or every test but those in |skip| when there are any: the
    runner's filter takes ":"-separated names and a leading "-" excludes."""
    if not skip:
        return "ktest all"
    return "ktest sel=" + ":".join(f"-{name}" for name in skip)


def run_kernel_tests(root: Path, out: Path, logdir: Path, timeout: float,
                     skip: list[str], commands: list[str] | None = None,
                     expected: int | None = None) -> bool:
    """"ktest all" in a dbg boot of its own, judged by `./ours ktest`.
    Its serial log is kept beside the boot logs as ktest.log. The tests in
    |skip| are left out, and the ktest line says how many. |commands| are typed
    in place of "ktest all", and between them must run |expected| tests."""
    started = time.monotonic()
    # Waited for here, where the line saying so is seen: `./ours ktest`'s
    # output is captured whole.
    slots = emu_instances.acquire()
    done = subprocess.run(
        [*command("ktest", root=root), "--out", str(out),
         "--boot-timeout", str(timeout), "--command-timeout", str(4 * timeout),
         *(commands or [ktest_command(skip)])],
        cwd=root, env=emu_instances.child_env(os.environ, slots),
        pass_fds=[slot.fileno() for slot in slots],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    for slot in slots:
        slot.close()
    elapsed = time.monotonic() - started

    serial = ""
    logs = re.findall(r"^log: (.+)$", done.stdout, re.M)
    log_path = logdir / "ktest.log"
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
    ok = done.returncode == 0 and bool(summaries)
    if ok and expected is not None and ran != expected:
        ok = False
        counts += f" · the image's symbols name {expected} such tests, ktest ran {ran}"
    left_out = f" · {len(skip)} left out: {', '.join(skip)}" if skip else ""
    print(f"{'ktest':<10} {'PASS' if ok else 'FAIL'}  {counts}{left_out} · {elapsed:.1f}s · log {log_path}")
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
