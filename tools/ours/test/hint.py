"""What to type to look at a failure under the debugger: the `./ours debug` line
for a kernel test that failed or a boot that panicked, which `./ours test`
prints under the failure. Whoever reads the failure, a person or an agent, then
has the command in front of them and need not remember that there is one.
"""
from __future__ import annotations

import os
import re
import shlex
from pathlib import Path

from ours.test.serial_log import PANIC_BANNER

# What `./ours debug` reads to boot the same machine.
MACHINE = ("SMP", "MEM", "NUMA", "MEMLESS", "SLIT", "DISK")
# The kernel's line for one failed check: its test, then where it is.
FAILED_CHECK = re.compile(r"ktest: FAIL (\S+) (\S+):(\d+):")
RUNNING = re.compile(r"ktest: RUN (\S+)")
TESTS = 3  # failed tests a line is printed for


def look(root: Path, out: Path, arguments: str) -> str:
    settings = []
    if out != root / "out/bringup.x86":
        settings.append(f"OUT={shlex.quote(os.path.relpath(out, root))}")
    settings += [f"{name}={shlex.quote(os.environ[name])}" for name in MACHINE
                 if os.environ.get(name)]
    return " ".join([*settings, "./ours run debug", arguments])


def kernel_tests(root: Path, out: Path, serial: str) -> list[str]:
    """The lines for a `ktest` run that failed, |serial| being its console: at
    a panic, in the test that was running; else at each failed check. Empty for
    a failure no breakpoint explains, such as a hang."""
    before, panicked, _ = serial.partition(PANIC_BANNER)
    if panicked:
        ran = RUNNING.findall(before)
        typed = f"--type 'ktest sel={ran[-1]}' " if ran else ""
        return [look(root, out, f"{typed}--break vpanic")]
    places: dict[str, str] = {}
    for name, file, line in FAILED_CHECK.findall(serial):
        # The base name: the compiler records the path from the build directory,
        # which lldb does not match.
        places.setdefault(name, f"{Path(file).name}:{line}")
    return [look(root, out, f"--type 'ktest sel={name}' --break {place}")
            for name, place in list(places.items())[:TESTS]]


def boot(root: Path, out: Path, tag: str) -> str:
    """The line for a boot of image |tag| that panicked."""
    image = "bringup x86 dbg.0 " if tag == "rel" else ""
    return look(root, out, f"{image}--break vpanic")
