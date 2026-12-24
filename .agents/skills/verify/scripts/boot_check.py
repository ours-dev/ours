#!/usr/bin/env python3
"""Build the ours kernel, run its host tests, boot both dev images under QEMU,
judge each, and run the kernel's tests.

Run from the repo root:

    python3 .agents/skills/verify/scripts/boot_check.py
    python3 .agents/skills/verify/scripts/boot_check.py --out out/mine
    python3 .agents/skills/verify/scripts/boot_check.py --only dbg --no-build

The host tests are every executable the default build compiles in the host
toolchain with testonly = true, asked of GN on each run (HostTests). They run
after the build and before the boots, under the same build slot
(scripts/host_gate.py), and one failing fails the check like a failing boot.

The kernel's tests are "ktest all", typed by scripts/kshell_run.py into one
more boot of the dbg image, once the other boots are over and only if that
image booted. They do not run beside them: some tests count what other CPUs
do in a window of time, and another machine on the host moves that.

A boot passes when the shell prints its closing "--- end ---" line, every
line the image requires (REQUIRED) appeared, no "FAILED" line appeared, and
nothing logged at error level -- panic() and a failed ASSERT both log at error
level before halting. The kernel never exits,
so each QEMU is killed as soon as its verdict is known or the timeout runs
out. Full serial logs stay on disk; only a summary is printed.

On dev (rel), once the PS/2 keyboard driver says it is ready, keys are typed
into the machine through a QEMU monitor of its own (KEYS), and the driver's
line for each is among the required ones: a key reaches a user-space driver
through the keyboard's interrupt line, end to end.

A boot whose console falls silent for SILENCE seconds between the kernel's
first line and the end marker has stopped: dbg logs thousands of lines a
second while any CPU runs, and rel's whole boot takes a few seconds. Every
image gets a QEMU monitor of its own, and it is then sent `nmi`, once. The
NMI reaches the boot CPU through LINT1, whatever its interrupt flag, and the
lockup detector (//kernel/lib/lockup_detector) takes an NMI that nothing in
the kernel sent as a request for every CPU's state: it prints the lockup
report and panics. The script reads on until the panic has replayed the
ring, or REPORT_GRACE runs out, and the verdict says the boot went silent and
names the report, which is printed and stays in the log. A boot already
quiet when its timeout comes is not killed until its silence has run its
course. A lockup report the detector makes by itself, for a CPU that stopped
taking its tick, is named in the verdict too.

--profile picks a profile of build/profiles.json: the machine, the build and
what is run (scripts/profiles.py). Its machine wins over environment variables
such as SMP=1, which otherwise pass straight through to scripts/qemu_boot.py,
and a flag wins over both.
"""

# macOS still ships Python 3.9 as python3; this keeps the annotations lazy.
from __future__ import annotations

import argparse
import collections
import concurrent.futures
import os
import re
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Callable

# The rule that finds the host tests is shared with scripts/cov_host.py.
# .agents/skills/verify/scripts/boot_check.py -> repo root
sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "scripts"))
import emu_instances  # noqa: E402
import host_gate  # noqa: E402
import host_tests  # noqa: E402
import named_tests  # noqa: E402
import profiles  # noqa: E402
import qemu_boot  # noqa: E402
from boot_logdir import log_directory  # noqa: E402

IMAGES = {
    # DEBUG_ASSERT compiled in: stops at the first failed assertion.
    "dbg": "kernel.dev.dbg_1.obi",
    # Assertions compiled out: runs on past the same bug, so it often crashes
    # somewhere else. Both images failing at the same point is evidence that
    # no assertion is masking anything.
    "rel": "kernel.dev.obi",
}

END_MARKER = "--- end ---"  # the last line system/app/shell/shell.cpp prints

# Lines an image must print besides the end marker, matched as substrings of a
# line. They come from other processes than the shell, so they may arrive
# after END_MARKER: the reader keeps going until the marker and every one of
# them have appeared, or the timeout runs out. On dev (rel), init is the root
# of the component tree and starts routing_checks, which checks the namespace
# it was given and says so
# (.agents/tasks/archive/2610/component-framework/PLAN.md, step 13), and echo,
# which routing_checks reaches through its sibling route and asks to stop, and
# whose exit the root reports (step 17), and files, whose service node `stop`
# routing_checks connects to last, and whose exit the root reports too
# (.agents/tasks/directory-capability, step 5). The root also says it holds the
# roots of the interrupt lines and I/O ports that userboot hands on
# (.agents/tasks/archive/2610/microkernel-interrupts/PLAN.md, step 9); dbg_1
# has no root, and its shell checks those resources itself. And the root starts
# the PS/2 keyboard driver, which says when it holds the keyboard's line and
# hands each key KEYS types to the shell.
REQUIRED = {
    "dbg": [],
    "rel": [
        "routing_checks: passed",
        "counters_checks: passed",
        "syscall_contract: passed",
        "init: echo exited with 0",
        "init: files exited with 0",
        "init: holding the IRQ and I/O port resources",
        "pc-ps2: ready",
        # What the command KEYS types prints. The line as typed has two spaces, so only the
        # command's own output matches: the keys reached the shell and it ran them.
        "ps2 OK",
    ],
}

# Keys typed into an image once a line says its shell takes the keyboard:
# that line, then each key as QEMU's `sendkey` names it. The monitor's
# `sendkey` presses each key and releases it, a modifier first and last, so
# "shift-o" is the driver's shift state. The keys spell `echo ps2  OK`. Only
# dev (rel) has the driver: it is a component of the root.
#
# They go to a monitor of their own, on a socket (Boot.start), and not to
# the one `-serial mon:stdio` puts behind Ctrl-A c (scripts/qemu_boot.py).
# That one shares stdout with COM1 and echoes each byte typed into it as a
# write of its own, which can fall between two of the writes, one per
# character, of a line the guest prints meanwhile. The line then has the
# echo inside it and no longer matches: the first key's own line is printed
# about when the second command is echoed, and a FAILED line split that way
# would let a failing boot pass.
KEYS = {
    "dbg": None,
    "rel": ("shell: keyboard ready",
            ["e", "c", "h", "o", "spc", "p", "s", "2", "spc", "spc", "shift-o", "shift-k", "ret"]),
}
# Seconds of console silence, after the kernel's first line and before the
# end marker, after which QEMU's monitor is sent `nmi`: the hang hunt's own
# measure (docs/repairs/261007/kernel-smp.md), and more than the lockup
# detector's 10 s threshold, so that a hang the detector can see from inside
# is reported by it first.
SILENCE = 15.0
# Seconds after the `nmi` for the report and the panic after it: the reporter
# waits up to 2 s for the other CPUs, and the report and the panic's replay of
# the ring take a few seconds more on the serial port.
REPORT_GRACE = 15.0
# Seconds of quiet that, when the timeout comes before the end marker, hold
# the timeout off until the quiet is a silence of SILENCE seconds and the
# report has come: dbg's boot takes most of the timeout, and a hang late in
# it would otherwise be killed before it could be asked for a report.
QUIET = 2.0
# The lockup report's first line, which says why it was made, and the first
# line of each CPU's block in it (//kernel/lib/lockup_detector/src/report.cpp).
# A CPU's register lines follow its first line; the report ends at the panic
# banner (kernel/top/panic.cpp), and the panic's replay of the ring, which
# repeats it, ends at RECENT_END.
REPORT_HEADER = re.compile(r"lockup: (?:cpu\d+ took no tick for \d+ s, found by cpu\d+"
                           r"|dump asked for by an NMI on cpu\d+)")
REPORT_BLOCK = re.compile(r"lockup: cpu\d+(?: \([^)]*\))? thread ")
PANIC_BANNER = "OURS KERNEL PANIC"
RECENT_END = "--- end of recent log ---"
REPORT_LINES = 80  # the most of a report kept for the summary; the log has it all
ANSI = re.compile(r"\x1b\[[0-9;=?]*[A-Za-z]")
# Log tags come as "[error]" (phys), "[123 error]" (early kernel, before
# per-CPU state) and "[123 cpu0 error]". Searched, not anchored: early serial
# output can glue stray bytes onto the front of a line. "Exception[divide
# error]" from a user fault test does not match.
LEVEL = r"\[(?:\d+ )?(?:cpu\d+ )?(?:{})\]"
ERROR_LINE = re.compile(LEVEL.format("error"))
FAILED_LINE = re.compile(r"\bFAILED\b")
# A line routing_checks prints when it passes without having run the checks a
# disk attached to the boot is there for: the pass stands, but it is not a
# disked pass. Keyed on the variable that attaches the disk, which this
# script and the boot it starts both read from the environment, so the image
# cannot say what only the boot knows. With the variable set, the line is a
# failure; without it, a boot that has no disk must keep passing.
ABSENT_WHEN_ATTACHED = {
    "DISK": "routing_checks: disk checks not run",
}
# Hidden from the printed context: the dbg image logs at debug and trace
# level, a great deal of it.
NOISE = re.compile(LEVEL.format("debug|trace"))
LTO_WARNING = "ignoring -lto_library"  # host linker noise, harmless

# Boot stages in order; the summary reports the furthest one reached.
MILESTONES = [
    ("firmware", re.compile(r"Booting `ours'")),
    ("phys", re.compile(r"boot-shim:")),
    ("kernel", re.compile(r"\[\d+ (?:cpu\d+ )?(?:info|debug|trace|warn|error)\]")),
    ("userboot", re.compile(r"^userboot: start")),
    ("init", re.compile(r"^init: started")),
    ("shell", re.compile(r"^shell: ")),
    ("end", re.compile(re.escape(END_MARKER))),
]
# From the kernel's first line there is a kernel to answer an NMI, and a
# console that should not fall silent.
KERNEL_STAGE = [name for name, _ in MILESTONES].index("kernel")

# Which executables are the host tests is scripts/host_tests.py's rule.
HOST_TEST_JOBS = 4       # beside two QEMUs; all of them take about 10s at this
HOST_TEST_TIMEOUT = 300  # seconds for one test binary

DEFAULT_OUT = "out/bringup.x86"
# The flags that shape the booted machine: what a profile may say of it, and
# the disk, which only a flag attaches.
MACHINE_FLAGS = (*profiles.MACHINE, "disk")

END_GRACE = 1.0    # seconds to keep reading after the end marker
ERROR_GRACE = 3.0  # seconds to keep reading after an error, for the dump


def repo_root() -> Path:
    try:
        top = subprocess.run(["git", "rev-parse", "--show-toplevel"],
                             check=True, capture_output=True, text=True)
        return Path(top.stdout.strip())
    except (OSError, subprocess.CalledProcessError):
        # .agents/skills/verify/scripts/boot_check.py -> repo root
        return Path(__file__).resolve().parents[4]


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


class HostTests:
    """Runs the host tests on a thread of its own, beside the boots.

    The list comes from GN rather than from this file, by the rule in
    scripts/host_tests.py, so a test is run as soon as it is in //:default.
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
            chosen = [(label, binary, []) for label, binary in host_tests.find(self.root, self.out)]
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

    def report(self) -> bool:
        if self.problem is not None:
            print(f"{'host-tests':<10} FAIL  {self.problem}")
            return False
        if self.count == 0:
            print(f"{'host-tests':<10} FAIL  GN found no host tests in //:default")
            return False
        passed = self.count - len(self.failures)
        ok = not self.failures
        print(f"{'host-tests':<10} {'PASS' if ok else 'FAIL'}  {passed} passed, "
              f"{len(self.failures)} failed · {self.elapsed:.1f}s · log {self.log_path}")
        for label, status, output in self.failures[:10]:
            print(f"  {label}: {status}")
            for line in output.strip().splitlines()[-8:]:
                print(f"    {line[:200]}")
        return ok


KTEST_SUMMARY = re.compile(r"ktest: SUMMARY ran=(\d+) passed=(\d+) failed=(\d+) skipped=(\d+)")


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
    """"ktest all" in a dbg boot of its own, judged by scripts/kshell_run.py.
    Its serial log is kept beside the boot logs as ktest.log. The tests in
    |skip| are left out, and the ktest line says how many. |commands| are typed
    in place of "ktest all", and between them must run |expected| tests."""
    started = time.monotonic()
    # Waited for here, where the line saying so is seen: kshell_run.py's
    # output is captured whole.
    slots = emu_instances.acquire()
    done = subprocess.run(
        [sys.executable, str(root / "scripts/kshell_run.py"), "--out", str(out),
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
    return ok


class Boot:
    def __init__(self, tag: str, root: Path, out: Path, logdir: Path, timeout: float):
        self.tag = tag
        self.root = root
        self.out = out
        self.image = out / IMAGES[tag]
        self.log_path = logdir / f"{tag}.log"
        self.monitor_log_path = logdir / f"{tag}.monitor.log"
        self.work = logdir / f"esp-{tag}"
        self.timeout = timeout

        self.reached = -1
        self.passed: list[str] = []
        self.skipped: list[str] = []
        self.failed: list[str] = []
        self.errors: list[str] = []
        self.after_error: list[str] = []
        self.tail: collections.deque[str] = collections.deque(maxlen=15)
        self.required = list(REQUIRED[tag])
        self.seen: set[str] = set()
        # The lines this boot must not print, given the disks it was started
        # with, and the ones it did print.
        self.forbidden = [(line, var) for var, line in ABSENT_WHEN_ATTACHED.items()
                          if os.environ.get(var)]
        self.unexpected: list[tuple[str, str]] = []
        self.keys = KEYS[tag]
        self.typed = False
        self.monitor: socket.socket | None = None  # this end of the image's monitor
        self.last_line = 0.0  # when the console last said anything
        self.nmi_at: float | None = None  # when the monitor was sent `nmi`, once
        self.nmi_quiet = 0.0  # how long the console had been silent then
        self.lockup_report: list[str] = []  # the lockup report, from its header to the banner
        self.in_report = False
        self.end_at: float | None = None
        self.stop_after: float | None = None  # monotonic deadline once verdict is known
        self.timed_out = False
        self.proc: subprocess.Popen[bytes] | None = None
        self.slots: list = []  # the QEMU slot, taken before start()
        self.reader: threading.Thread | None = None

    def start(self) -> None:
        env = dict(os.environ, OUT=str(self.out), IMAGE=str(self.image), WORK=str(self.work))
        self.started = time.monotonic()
        self.last_line = self.started
        # QEMU gets a monitor on one end of a socket pair, a descriptor it
        # inherits (qemu_boot.py passes extra arguments on to QEMU), and this
        # script keeps the other end, to type keys into on rel and `nmi` into
        # on a silent boot. Nothing the monitor writes reaches the serial log.
        self.monitor, far = socket.socketpair()
        qemu_args = ["-chardev", f"socket,id=monitor,fd={far.fileno()}",
                     "-monitor", "chardev:monitor"]
        env = emu_instances.child_env(env, self.slots, log=self.log_path)
        env["OURS_EMU_KIND"] = f"boot-{self.tag}"
        # qemu_boot.py execs QEMU, so this pid becomes QEMU itself, and the
        # inherited descriptor stays open across the exec.
        self.proc = subprocess.Popen([sys.executable, "scripts/qemu_boot.py", *qemu_args],
                                     cwd=self.root, env=env,
                                     stdin=subprocess.DEVNULL,
                                     pass_fds=[far.fileno(), *(s.fileno() for s in self.slots)],
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        # QEMU's alone from here, so its exit is the monitor's end of file.
        far.close()
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def type_keys(self) -> None:
        """Types the image's KEYS through its monitor, once."""
        assert self.monitor is not None and self.keys is not None
        self.typed = True
        commands = "".join(f"sendkey {key}\n" for key in self.keys[1]).encode()
        try:
            self.monitor.sendall(commands)
        except OSError:
            # QEMU has gone already: the verdict says why, and the keys'
            # lines are missing from it.
            pass

    def send_nmi(self, now: float) -> None:
        """Sends QEMU's monitor `nmi` once the console has been silent for
        SILENCE seconds, between the kernel's first line and the end marker,
        once per boot, and not once a verdict is in: a panic under way has
        its own report to finish. The boot is then given REPORT_GRACE for the
        report, in place of its timeout."""
        assert self.monitor is not None
        if (self.nmi_at is not None or self.reached < KERNEL_STAGE or self.end_at is not None
                or self.stop_after is not None):
            return
        quiet = now - self.last_line
        if quiet < SILENCE:
            return
        # The deadline before the mark: feed() reads the mark on its own
        # thread, and moves the deadline once the mark is set.
        self.stop_after = now + REPORT_GRACE
        self.nmi_quiet = quiet
        self.nmi_at = now
        try:
            self.monitor.sendall(b"nmi\n")
        except OSError:
            # QEMU has gone already, which the next poll() sees.
            pass

    def falling_silent(self, now: float) -> bool:
        """Whether the console has been quiet for QUIET seconds before the
        end marker, with no `nmi` sent yet: a silence that send_nmi() will
        turn into a report if it lasts, which the timeout waits for."""
        return (self.nmi_at is None and self.end_at is None and self.reached >= KERNEL_STAGE
                and now - self.last_line >= QUIET)

    def read(self) -> None:
        assert self.proc is not None and self.proc.stdout is not None
        with open(self.log_path, "wb") as log:
            for raw in self.proc.stdout:
                log.write(raw)
                self.feed(ANSI.sub("", raw.decode("utf-8", "replace")).rstrip("\r\n"))

    def feed(self, line: str) -> None:
        now = time.monotonic()
        self.last_line = now
        for i in range(self.reached + 1, len(MILESTONES)):
            if MILESTONES[i][1].search(line):
                self.reached = i
        if "checks passed" in line:
            self.passed.append(line)
        elif line.startswith("shell:") and "skipped" in line:
            self.skipped.append(line)
        if FAILED_LINE.search(line):
            self.failed.append(line)
        if self.errors and len(self.after_error) < 25:
            self.after_error.append(line)
        if ERROR_LINE.search(line):
            self.errors.append(line)
            if self.stop_after is None:
                self.stop_after = now + ERROR_GRACE
        self.keep_report(line)
        if self.nmi_at is not None and RECENT_END in line:
            # The panic after the report has replayed the ring: what is left
            # is the crash record and the reset.
            self.stop_after = min(self.stop_after, now + END_GRACE)
        for required in self.required:
            if required in line:
                self.seen.add(required)
        for forbidden, var in self.forbidden:
            if forbidden in line:
                self.unexpected.append((forbidden, var))
        if self.keys and not self.typed and self.keys[0] in line:
            self.type_keys()
        if END_MARKER in line and self.end_at is None:
            self.end_at = now - self.started
        # Done once the shell has finished and every required line is in,
        # whichever came last -- or, once it has finished, as soon as a
        # FAILED line has decided the verdict: a required line may then never
        # come (routing_checks prints "passed" only when nothing failed), and
        # waiting for it would only run the timeout out.
        if (self.end_at is not None and self.stop_after is None
                and (not self.missing() or self.failed or self.unexpected)):
            self.stop_after = now + END_GRACE
        if line.strip() and not NOISE.search(line):
            self.tail.append(line)

    def keep_report(self, line: str) -> None:
        """Keeps the lockup report's lines, from its header to the panic
        banner, for the summary."""
        if not self.lockup_report and REPORT_HEADER.search(line):
            self.in_report = True
        if PANIC_BANNER in line:
            self.in_report = False
        if self.in_report and len(self.lockup_report) < REPORT_LINES and line.strip() \
                and not NOISE.search(line):
            self.lockup_report.append(line)

    def missing(self) -> list[str]:
        """The required lines that have not appeared yet."""
        return [r for r in self.required if r not in self.seen]

    def poll(self) -> bool:
        """Kill QEMU when its time is up; return True once it is gone."""
        assert self.proc is not None
        if self.proc.poll() is not None:
            return True
        now = time.monotonic()
        self.send_nmi(now)
        # Once a deadline is set, it is the one that counts, past the
        # timeout too: the grace for a report that an `nmi` asked for, or
        # the dump after an error, is not cut short.
        if self.stop_after is not None:
            if now >= self.stop_after:
                self.proc.kill()
        elif now - self.started >= self.timeout and not self.falling_silent(now):
            self.timed_out = self.end_at is None or bool(self.missing())
            self.proc.kill()
        return False

    def finish(self) -> None:
        assert self.proc is not None and self.reader is not None
        self.proc.wait()
        for slot in self.slots:
            slot.close()
        self.reader.join(timeout=5)
        assert self.monitor is not None
        # QEMU is gone, so what its monitor answered ends here. It is kept
        # beside the serial log: a key or an `nmi` QEMU refused says why in it.
        with self.monitor, open(self.monitor_log_path, "wb") as log:
            self.monitor.settimeout(1)
            try:
                while chunk := self.monitor.recv(4096):
                    log.write(chunk)
            except OSError:
                pass

    def lockup_summary(self) -> str:
        """What the lockup report says about itself: its header and how many
        CPU blocks it has. Only for a report that came."""
        # The report is kept from its header on.
        header = REPORT_HEADER.search(self.lockup_report[0])
        assert header is not None
        blocks = sum(1 for l in self.lockup_report if REPORT_BLOCK.search(l))
        return f"lockup report, {header.group(0)}, {blocks} CPU blocks"

    def verdict(self) -> tuple[bool, str]:
        if self.nmi_at is not None:
            what = f"no lockup report within {REPORT_GRACE:.0f}s"
            if self.lockup_report:
                what = f"{self.lockup_summary()} (printed below, kept in the log)"
            return False, (f"console silent for {self.nmi_quiet:.0f}s before the end, so QEMU was "
                           f"sent `nmi`: {what}")
        if self.lockup_report:
            return False, f"{self.lockup_summary()} (printed below, kept in the log)"
        if self.errors:
            return False, "error-level line (panic or failed ASSERT)"
        if self.failed:
            return False, f"{len(self.failed)} FAILED line(s)"
        if self.unexpected:
            line, var = self.unexpected[0]
            return False, f'"{line}" with {var} attached: the pass is not a disked pass'
        if self.end_at is None:
            if self.timed_out:
                return False, f'no "{END_MARKER}" within {self.timeout:.0f}s (hung or looping)'
            return False, f"QEMU exited (rc {self.proc.returncode}) before the shell finished -- reset or triple fault?"
        if self.missing():
            lines = ", ".join(f'"{r}"' for r in self.missing())
            return False, f"no {lines} within {self.timeout:.0f}s"
        return True, f"shell finished at {self.end_at:.1f}s"

    def report(self) -> bool:
        ok, why = self.verdict()
        stage = MILESTONES[self.reached][0] if self.reached >= 0 else "nothing"
        required = ""
        if self.required:
            required = f" · {len(self.seen)}/{len(self.required)} required"
        print(f"{self.tag:<10} {'PASS' if ok else 'FAIL'}  {why} · "
              f"{len(self.passed)} passed, {len(self.skipped)} skipped, {len(self.failed)} failed"
              f"{required} · {len(self.errors)} error line(s) · reached: {stage}")
        if not ok:
            sections = [("FAILED lines", self.failed[:10]),
                        ("error lines", self.errors[:5]),
                        ("after the first error", self.after_error),
                        ("last lines (debug/trace hidden)", list(self.tail))]
            if self.lockup_report:
                # The report is the error lines and more, and the last lines
                # are the panic's replay of it: it is shown whole instead.
                sections = [("FAILED lines", self.failed[:10]),
                            ("lockup report", self.lockup_report)]
            for title, lines in sections:
                if lines:
                    print(f"  {title}:")
                    for l in lines:
                        print(f"    {l[:200]}")
        return ok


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
    parser.add_argument("--product", default="bringup.x86", help="product.arch for tools/set.py if --out is unconfigured")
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
                                        "scripts/qemu_boot.py of the same name)")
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
    return (run_named if args.names else run_check)(root, out, args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
