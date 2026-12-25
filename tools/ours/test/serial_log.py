"""What the kernel writes to its serial console, as the scripts read it, and how
long they wait for it. A boot's verdict (boot.py) and a kernel-shell session
(console.py, verdict.py) read the same words.
"""

from __future__ import annotations

import re

IMAGES = {
    # DEBUG_ASSERT compiled in: stops at the first failed assertion.
    "dbg": "kernel.dev.dbg_1.obi",
    # Assertions compiled out: runs on past the same bug, so it often crashes
    # somewhere else. Both images failing at the same point is evidence that
    # no assertion is masking anything.
    "rel": "kernel.dev.obi",
}

END_MARKER = "--- end ---"  # the last line system/app/shell/shell.cpp prints
PROMPT = "kshell> "  # what kernel/lib/kshell writes before it reads a line
# The line a kernel panic report starts with, and the one that ends the panic's
# replay of the record ring (kernel/top/panic.cpp).
PANIC_BANNER = "OURS KERNEL PANIC"
RECENT_END = "--- end of recent log ---"

ANSI = re.compile(r"\x1b\[[0-9;=?]*[A-Za-z]")
# Log tags come as "[error]" (phys), "[123 error]" (early kernel, before
# per-CPU state) and "[123 cpu0 error]". Searched, not anchored: early serial
# output can glue stray bytes onto the front of a line. "Exception[divide
# error]" from a user fault test does not match.
LEVEL = r"\[(?:\d+ )?(?:cpu\d+ )?(?:{})\]"
ERROR_LINE = re.compile(LEVEL.format("error"))
FAILED_LINE = re.compile(r"\bFAILED\b")
# What is hidden from printed context: the dbg image logs at debug and trace
# level, a great deal of it.
NOISE = re.compile(LEVEL.format("debug|trace"))
# The kernel test runner's grammar (//kernel/lib/ktest/src/runner.cpp): a run
# ends at its summary.
KTEST_SUMMARY = re.compile(r"ktest: SUMMARY ran=(\d+) passed=(\d+) failed=(\d+) skipped=(\d+)")
# A run's own end: its summary, or the error line the paths that cannot start
# a run print instead (empty registry, duplicate name, usage error).
KTEST_END = re.compile(r"ktest: (?:SUMMARY|ERROR)[^\n]*\n")

# Seconds of console silence, once the kernel has spoken, after which QEMU's
# monitor is sent `nmi`: the hang hunt's own measure
# (docs/repairs/261007/kernel-smp.md), and more than the lockup detector's 10 s
# threshold, so that a hang the detector can see from inside is mostly reported
# by it first.
SILENCE = 15.0
# Seconds after the `nmi` for its report and the panic after it to come out:
# the reporter waits up to 2 s for the other CPUs, and the report and the
# panic's replay of the ring take a few seconds more on the serial port.
REPORT_GRACE = 15.0
# Seconds of quiet that, when a deadline comes, hold the deadline off until the
# quiet is a silence of SILENCE seconds and the report has come: a hang late in
# a wait would otherwise be killed before it could be asked for a report.
QUIET = 2.0
